/* innov_transcript.js - 犀照「询问实时同传记录终端」前端面板（双端同源）
 * 挂载：案件详情 → window.XzTranscript.attachCaseDetail(box, caseId)
 * 后端接口（基址 (window.__xzApiBase || 'http://127.0.0.1:8766')）：
 *   POST /transcript/action   统一入口，请求 JSON 内含 action：
 *     session.create / segment.append / session.get / session.list / session.delete / session.summarize
 * 功能：询问/讯问会话的实时转写字幕（浏览器麦克风录音分段 → 复用现有 ASR 命令 'asr' 或 POST /voice/asr
 *       → 非空文本作为 source=asr 的新分段追加）；手动输入追加（source=manual）；会话新建/切换/删除；
 *       字幕区按 seq 展示 `[seq] 说话人徽章 · 时间 · 文本`；大模型生成会话摘要与待核实问题并展示；
 *       复制文本 / 复制 Markdown / 导出 .md / 导出 JSON；无 TTS。
 * 安全：所有用户输入与后端文本一律通过 textContent 渲染，不拼接 HTML（防 XSS）；
 *       ASR 不可用或失败时如实提示，绝不伪造转写文本。
 * 供其它脚本调用：createSession / appendSegment / listSessions / getSession / deleteSession / summarize。
 */
(function () {
  'use strict';
  if (typeof window !== 'undefined' && window.XzTranscript && window.XzTranscript.attachCaseDetail) return;

  var STYLE_ID = 'xzTranscriptStyle';
  var injected = false;

  /* 说话人选项（与后端自由文本兼容，缺省“未知”） */
  var SPEAKERS = ['办案人员', '被询问人', '未知'];
  var SOURCE_LABEL = { asr: '语音转写', manual: '手动输入' };
  var SEG_TEXT_MAX_BYTES = 4000;

  function injectStyle() {
    if (injected) return;
    if (document.getElementById(STYLE_ID)) { injected = true; return; }
    var s = document.createElement('style');
    s.id = STYLE_ID;
    s.textContent = [
      '.atr-root{margin:6px 0 4px;border:1px solid rgba(14,165,233,.38);border-radius:14px;background:linear-gradient(180deg,rgba(255,255,255,.98),rgba(246,250,254,.97));padding:12px 14px;display:flex;flex-direction:column;gap:9px;color:#1b2436;font-size:12px;line-height:1.55;box-sizing:border-box}',
      '.atr-root *{box-sizing:border-box}',
      '.atr-head{display:flex;align-items:center;gap:8px;flex-wrap:wrap}',
      '.atr-title{font-size:14px;font-weight:700}',
      '.atr-sub{font-size:10.5px;color:#7a879f}',
      '.atr-tools{margin-left:auto;display:flex;gap:6px;flex-wrap:wrap}',
      '.atr-btn{height:28px;font-size:11px;padding:0 10px;border-radius:8px;border:1px solid rgba(23,38,74,.12);background:#fff;color:#1b2436;cursor:pointer;font-family:inherit;white-space:nowrap}',
      '.atr-btn:hover{border-color:rgba(14,165,233,.6);color:#0b6a8a;background:rgba(14,165,233,.06)}',
      '.atr-btn:disabled{opacity:.55;cursor:not-allowed}',
      '.atr-btn.primary{background:linear-gradient(120deg,#0284c7,#0ea5e9);border-color:transparent;color:#fff;font-weight:700}',
      '.atr-btn.rec{background:linear-gradient(120deg,#dc2626,#ef4444);border-color:transparent;color:#fff;font-weight:700}',
      '.atr-btn.danger{color:#a32857;border-color:rgba(255,93,162,.35)}',
      '.atr-btn.danger:hover{background:rgba(255,93,162,.08)}',
      '.atr-hint{font-size:10px;color:#7a879f;line-height:1.5;border:1px dashed rgba(14,165,233,.35);border-radius:8px;padding:4px 8px;background:rgba(14,165,233,.04)}',
      '.atr-row{display:flex;align-items:center;gap:6px;flex-wrap:wrap}',
      '.atr-card{border:1px solid rgba(23,38,74,.08);border-radius:11px;background:#fff;padding:9px 11px;display:flex;flex-direction:column;gap:7px}',
      '.atr-card-h{display:flex;align-items:center;gap:6px;font-size:11.5px;font-weight:700;flex-wrap:wrap}',
      '.atr-select,.atr-input{border:1px solid rgba(23,38,74,.14);border-radius:8px;padding:4px 8px;font-size:11px;font-family:inherit;color:#1b2436;background:#fff;outline:none;height:28px}',
      '.atr-select:focus,.atr-input:focus{border-color:rgba(14,165,233,.7);box-shadow:0 0 0 2px rgba(14,165,233,.12)}',
      '.atr-input.grow{flex:1;min-width:160px}',
      '.atr-titleinput{width:190px}',
      '.atr-meta{font-size:10.5px;color:#5c6880;word-break:break-word}',
      '.atr-meta b{color:#0b6a8a;font-weight:700}',
      '.atr-dot{display:inline-block;width:8px;height:8px;border-radius:50%;background:#94a3b8;margin-right:4px;vertical-align:middle}',
      '.atr-dot.on{background:#ef4444;box-shadow:0 0 0 3px rgba(239,68,68,.18)}',
      '.atr-status{font-size:11px;color:#4a5670;white-space:pre-wrap;word-break:break-word}',
      '.atr-status.err{color:#a32857}.atr-status.ok{color:#1e7d4f}',
      '.atr-errbox{font-size:11px;color:#a32857;background:rgba(255,93,162,.08);border:1px solid rgba(255,93,162,.35);border-radius:8px;padding:5px 8px;word-break:break-word;white-space:pre-wrap}',
      '.atr-subs{height:240px;overflow-y:auto;border:1px solid rgba(23,38,74,.1);border-radius:11px;background:#0f172a;color:#e2e8f0;padding:8px 10px;display:flex;flex-direction:column;gap:6px}',
      '.atr-subline{font-size:12px;line-height:1.6;word-break:break-word;white-space:pre-wrap;display:flex;align-items:flex-start;gap:6px;flex-wrap:wrap}',
      '.atr-seq{font-family:Consolas,monospace;font-size:10px;color:#7dd3fc;flex:0 0 auto}',
      '.atr-badge{font-size:9.5px;font-weight:700;padding:0 7px;border-radius:7px;border:1px solid rgba(255,255,255,.22);flex:0 0 auto}',
      '.atr-badge.police{background:rgba(56,189,248,.22);color:#7dd3fc;border-color:rgba(56,189,248,.5)}',
      '.atr-badge.subject{background:rgba(245,158,11,.22);color:#fcd34d;border-color:rgba(245,158,11,.55)}',
      '.atr-badge.unknown{background:rgba(148,163,184,.22);color:#cbd5e1;border-color:rgba(148,163,184,.5)}',
      '.atr-time{font-size:10px;font-family:Consolas,monospace;color:#94a3b8;flex:0 0 auto}',
      '.atr-text{flex:1;min-width:120px}',
      '.atr-src{font-size:9px;color:#94a3b8;flex:0 0 auto}',
      '.atr-empty{font-size:11px;color:#8b96ab;padding:4px 2px}',
      '.atr-subs .atr-empty{color:#94a3b8}',
      '.atr-summary{display:flex;flex-direction:column;gap:8px}',
      '.atr-sumbox{border:1px solid rgba(14,165,233,.35);border-radius:12px;background:#fff;padding:10px 12px;display:flex;flex-direction:column;gap:8px}',
      '.atr-sumhead{display:flex;align-items:center;gap:6px;flex-wrap:wrap}',
      '.atr-review{font-size:10px;font-weight:700;color:#a32857;background:rgba(255,93,162,.1);border:1px solid rgba(255,93,162,.4);border-radius:7px;padding:1px 7px}',
      '.atr-sumtext{font-size:12px;line-height:1.65;color:#1b2436;word-break:break-word;white-space:pre-wrap}',
      '.atr-sumgrid{display:grid;grid-template-columns:repeat(2,minmax(0,1fr));gap:8px}',
      '.atr-sumcol{display:flex;flex-direction:column;gap:4px;min-width:0}',
      '.atr-sumcol h4{margin:0;font-size:11px;color:#44506a}',
      '.atr-sumlist{margin:0;padding-left:18px;font-size:11.5px;line-height:1.6;word-break:break-word}',
      '.atr-stats{display:flex;gap:5px;flex-wrap:wrap}',
      '.atr-stat{font-size:10.5px;padding:1px 8px;border-radius:8px;border:1px solid rgba(23,38,74,.1);background:#f8fafc;color:#44506a}',
      '.atr-stat b{font-weight:700;color:#0b6a8a;margin-left:3px}',
      '.atr-actions{display:flex;align-items:center;gap:6px;flex-wrap:wrap}',
      '@media(max-width:760px){.atr-sumgrid{grid-template-columns:minmax(0,1fr)}}'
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
  function str(v) { return v == null ? '' : String(v); }
  function clip(s, n) { s = str(s); return s.length > n ? (s.slice(0, n) + '…') : s; }
  function cloneShallow(o) {
    var r = {}, k;
    for (k in o) { if (Object.prototype.hasOwnProperty.call(o, k)) r[k] = o[k]; }
    return r;
  }

  /* ================= 纯逻辑（供 Node 自测与其他脚本复用） ================= */

  /* UTF-8 字节长度（与服务端 4000 字节文本上限口径一致） */
  function utf8ByteLen(s) {
    s = str(s);
    var n = 0, i, c;
    for (i = 0; i < s.length; i++) {
      c = s.charCodeAt(i);
      if (c < 0x80) n += 1;
      else if (c < 0x800) n += 2;
      else if (c >= 0xD800 && c <= 0xDBFF && i + 1 < s.length) { n += 4; i++; }
      else n += 3;
    }
    return n;
  }

  function speakerKey(name) {
    var s = str(name).trim();
    if (!s || s === '未知') return 'unknown';
    if (s === '办案人员') return 'police';
    if (s === '被询问人') return 'subject';
    return 'unknown';
  }

  function speakerLabel(name) {
    var s = str(name).trim();
    return s || '未知';
  }

  function sourceLabel(src) {
    var k = str(src).toLowerCase();
    return SOURCE_LABEL[k] || (k || '未知来源');
  }

  function normalizeSegment(seg) {
    seg = (seg && typeof seg === 'object') ? seg : {};
    var id = Number(seg.id), seq = Number(seg.seq);
    return {
      id: isFinite(id) ? id : null,
      seq: isFinite(seq) ? seq : 0,
      speaker: speakerLabel(seg.speaker),
      text: str(seg.text),
      ts: str(seg.ts),
      source: str(seg.source).toLowerCase() || 'manual'
    };
  }

  function normalizeSession(s) {
    s = (s && typeof s === 'object') ? s : {};
    var cnt = Number(s.segment_count);
    return {
      id: str(s.id),
      case_id: str(s.case_id),
      title: str(s.title) || '未命名会话',
      status: str(s.status) || 'open',
      started_at: str(s.started_at),
      ended_at: str(s.ended_at),
      created_at: str(s.created_at),
      segment_count: isFinite(cnt) ? cnt : 0,
      last_ts: str(s.last_ts)
    };
  }

  /* 按 seq 升序（同 seq 按 id 升序） */
  function sortSegments(list) {
    var arr = (Array.isArray(list) ? list.slice() : []);
    arr.sort(function (a, b) {
      var sa = Number(a && a.seq) || 0, sb = Number(b && b.seq) || 0;
      if (sa !== sb) return sa - sb;
      var ia = Number(a && a.id) || 0, ib = Number(b && b.id) || 0;
      return ia - ib;
    });
    return arr;
  }

  function formatTime(iso) {
    var s = str(iso);
    if (!s) return '';
    return s.replace('T', ' ').replace(/Z$/i, '').replace(/\.\d+$/, '').slice(0, 19);
  }

  /* 手动输入校验：去首尾空白；空拒绝；>4000 字节拒绝（与后端一致） */
  function validateManualInput(text) {
    var t = str(text).replace(/^\s+|\s+$/g, '');
    if (!t) return { ok: false, text: '', message: '请输入要追加的文本内容' };
    var bytes = utf8ByteLen(t);
    if (bytes > SEG_TEXT_MAX_BYTES) {
      return { ok: false, text: '', message: '文本超过 ' + SEG_TEXT_MAX_BYTES + ' 字节上限（当前 ' + bytes + ' 字节），请拆分为多条分段' };
    }
    return { ok: true, text: t, message: '' };
  }

  /* 构造 session.create 请求体 */
  function buildCreatePayload(opts) {
    opts = (opts && typeof opts === 'object') ? opts : {};
    var cid = str(opts.case_id).trim();
    if (!cid) return { ok: false, message: '缺少 case_id，无法新建询问会话', payload: null };
    var title = str(opts.title).replace(/^\s+|\s+$/g, '');
    if (utf8ByteLen(title) > 200) return { ok: false, message: '会话标题过长（上限 200 字节）', payload: null };
    var p = { action: 'session.create', case_id: cid, title: title || '未命名会话' };
    if (opts.actor) p.actor = str(opts.actor);
    return { ok: true, message: '', payload: p };
  }

  /* 构造 segment.append 请求体 */
  function buildAppendPayload(opts) {
    opts = (opts && typeof opts === 'object') ? opts : {};
    var sid = str(opts.session_id).trim();
    if (!sid) return { ok: false, message: '尚无可用的询问会话：请先新建会话', payload: null };
    var v = validateManualInput(opts.text);
    if (!v.ok) return { ok: false, message: v.message, payload: null };
    var spk = str(opts.speaker).trim() || '未知';
    if (utf8ByteLen(spk) > 64) spk = spk.slice(0, 21);
    var src = str(opts.source).trim().toLowerCase() || 'manual';
    if (utf8ByteLen(src) > 32) src = src.slice(0, 32);
    var p = { action: 'segment.append', session_id: sid, speaker: spk, text: v.text, source: src };
    if (opts.case_id) p.case_id = str(opts.case_id);
    if (opts.actor) p.actor = str(opts.actor);
    return { ok: true, message: '', payload: p };
  }

  /* 单行字幕文本：[seq] 说话人 · 时间 · 文本 */
  function formatSegmentLine(seg) {
    var s = normalizeSegment(seg);
    return '[' + s.seq + '] ' + s.speaker + ' · ' + (formatTime(s.ts) || '—') + ' · ' + s.text;
  }

  /* 纯文本导出（字幕全文） */
  function formatDialogueText(session, segments) {
    var s = normalizeSession(session);
    var segs = sortSegments(segments || []);
    var lines = [];
    lines.push('询问实时同传记录');
    lines.push('会话：' + (s.title || '未命名会话') + (s.id ? '（' + s.id + '）' : ''));
    if (s.case_id) lines.push('案件：' + s.case_id);
    if (s.started_at) lines.push('开始时间：' + formatTime(s.started_at));
    lines.push('分段数：' + segs.length);
    lines.push('----------------------------------------');
    var i;
    for (i = 0; i < segs.length; i++) lines.push(formatSegmentLine(segs[i]));
    if (!segs.length) lines.push('（暂无转写分段）');
    lines.push('');
    return lines.join('\n');
  }

  function escapeMd(s) {
    return str(s).replace(/\\/g, '\\\\').replace(/\|/g, '\\|').replace(/\r?\n/g, ' ');
  }

  function formatSummaryMarkdown(sum) {
    if (!sum || typeof sum !== 'object') return '';
    var lines = [];
    lines.push('### 会话摘要（大模型辅助生成 · 需人工复核）');
    lines.push('');
    lines.push('**摘要**：' + str(sum.summary || '（无）'));
    lines.push('');
    var kp = Array.isArray(sum.key_points) ? sum.key_points : [];
    lines.push('**关键要点**：');
    if (kp.length) { var i; for (i = 0; i < kp.length; i++) lines.push((i + 1) + '. ' + str(kp[i])); }
    else lines.push('- （无）');
    lines.push('');
    var qs = Array.isArray(sum.questions_to_verify) ? sum.questions_to_verify : [];
    lines.push('**待核实问题**：');
    if (qs.length) { var j; for (j = 0; j < qs.length; j++) lines.push((j + 1) + '. ' + str(qs[j])); }
    else lines.push('- （无）');
    lines.push('');
    var ss = Array.isArray(sum.speaker_stats) ? sum.speaker_stats : [];
    lines.push('**说话人统计**：');
    if (ss.length) {
      lines.push('| 说话人 | 分段数 | 字数 |');
      lines.push('| --- | --- | --- |');
      var k;
      for (k = 0; k < ss.length; k++) {
        var st = ss[k] || {};
        lines.push('| ' + escapeMd(st.speaker || '未知') + ' | ' + (Number(st.segments) || 0) + ' | ' + (Number(st.chars) || 0) + ' |');
      }
    } else lines.push('- （无）');
    lines.push('');
    if (sum.truncated) lines.push('> 注意：会话分段总长度超过提示词上限，摘要仅基于前 ' + (sum.included_segments != null ? sum.included_segments : '部分') + ' 条分段。');
    lines.push('> 本摘要由大模型基于转写分段辅助生成，可能存在遗漏或偏差，需人工复核后方可作为办案参考。');
    lines.push('');
    return lines.join('\n');
  }

  function formatMarkdown(session, segments, sum, nowIso) {
    var s = normalizeSession(session);
    var segs = sortSegments(segments || []);
    var lines = [];
    lines.push('# 询问实时同传记录');
    lines.push('');
    lines.push('- 会话：' + (s.title || '未命名会话'));
    if (s.id) lines.push('- 会话 ID：`' + s.id + '`');
    if (s.case_id) lines.push('- 案件：' + s.case_id);
    if (s.started_at) lines.push('- 开始时间：' + formatTime(s.started_at));
    lines.push('- 分段数：' + segs.length);
    if (nowIso) lines.push('- 导出时间：' + formatTime(nowIso));
    lines.push('');
    lines.push('## 转写字幕');
    lines.push('');
    if (segs.length) {
      var i;
      for (i = 0; i < segs.length; i++) {
        var g = segs[i];
        lines.push('- **[#' + g.seq + '] ' + escapeMd(g.speaker) + '**（' + (formatTime(g.ts) || '—') + '，' + escapeMd(sourceLabel(g.source)) + '）：' + escapeMd(g.text));
      }
    } else lines.push('（暂无转写分段）');
    lines.push('');
    if (sum && typeof sum === 'object') lines.push(formatSummaryMarkdown(sum));
    return lines.join('\n');
  }

  function formatExportJson(session, segments, sum, nowIso) {
    var s = normalizeSession(session);
    var segs = sortSegments(segments || []);
    var out = {
      exported_at: str(nowIso),
      session: s,
      segments: segs,
      summary: sum || null
    };
    return JSON.stringify(out, null, 2);
  }

  function safeName(s) {
    return str(s).replace(/[^0-9A-Za-z_\-]+/g, '_').slice(0, 40) || 'session';
  }
  function stamp() {
    var d = new Date();
    function p2(n) { return n < 10 ? ('0' + n) : String(n); }
    return String(d.getFullYear()) + p2(d.getMonth() + 1) + p2(d.getDate()) + '_' + p2(d.getHours()) + p2(d.getMinutes()) + p2(d.getSeconds());
  }

  function explainError(res) {
    res = res || {};
    var msg = str(res.message || res.error || '未知错误');
    var code = str(res.code || (res.data && res.data.code) || '');
    if (res.notFound) {
      return '接口 /transcript/action 不可用（HTTP ' + (res.status || 404) + '）：后端可能尚未接入「询问实时同传记录」路由，请确认 agent_api.c 已添加 POST /transcript/action 并重启后端。';
    }
    if (res.network) {
      return msg + '（请确认后端服务已启动：' + apiBase() + '）';
    }
    return code ? ('[' + code + '] ' + msg) : msg;
  }

  /* ================= HTTP 调用 ================= */

  var panels = [];
  var lastCaseId = '';

  function apiBase() {
    return (typeof window !== 'undefined' && window.__xzApiBase) || 'http://127.0.0.1:8766';
  }

  /* 统一 POST /transcript/action；返回 {ok:true, data, status} 或 {ok:false, message, code, status, notFound, network} */
  function postJson(payload) {
    var body = payload || {};
    return fetch(apiBase() + '/transcript/action', {
      method: 'POST',
      headers: { 'Content-Type': 'application/json' },
      body: JSON.stringify(body)
    }).then(function (resp) {
      return resp.text().then(function (text) {
        var data = null;
        if (text) { try { data = JSON.parse(text); } catch (e3) { data = null; } }
        if (!resp.ok) {
          var m1 = (data && (data.message || data.error || data.msg)) || '';
          return {
            ok: false, status: resp.status,
            notFound: resp.status === 404 || resp.status === 405,
            code: (data && data.code) || '',
            message: m1 || ('HTTP ' + resp.status)
          };
        }
        if (!data || typeof data !== 'object') {
          return { ok: false, status: resp.status, message: '后端返回内容不是有效 JSON：' + clip(text, 120) };
        }
        if (data.ok === false) {
          return { ok: false, status: resp.status, data: data, code: data.code || '', message: (data.message || data.error || data.msg || '后端返回 ok=false') };
        }
        return { ok: true, status: resp.status, data: data };
      });
    }).catch(function (e) {
      return { ok: false, network: true, message: '网络请求失败：' + (e && e.message ? e.message : String(e)) };
    });
  }

  function act(action, extra) {
    var p = cloneShallow(extra && typeof extra === 'object' ? extra : {});
    p.action = action;
    return postJson(p);
  }

  function refreshPanels(cid) {
    var i;
    for (i = 0; i < panels.length; i++) {
      var p = panels[i];
      if (p && !p.disposed && String(p.caseId) === String(cid) && typeof p.reload === 'function') {
        try { p.reload(); } catch (e) {}
      }
    }
  }

  /* ---------- 对外 API ---------- */

  /* 公共实现：refresh=true 时成功后通知其它同案件面板刷新（面板内部调用走 refresh=false，自行合并结果） */
  function createSessionCore(opts, refresh) {
    var o = (opts && typeof opts === 'object') ? cloneShallow(opts) : {};
    if (!o.case_id) o.case_id = lastCaseId;
    var b = buildCreatePayload(o);
    if (!b.ok) return Promise.resolve({ ok: false, message: b.message });
    return postJson(b.payload).then(function (res) {
      if (res.ok && refresh) { try { refreshPanels(b.payload.case_id); } catch (e) {} }
      return res;
    });
  }

  function appendSegmentCore(opts, refresh) {
    var o = (opts && typeof opts === 'object') ? cloneShallow(opts) : {};
    if (!o.case_id) o.case_id = lastCaseId;
    var b = buildAppendPayload(o);
    if (!b.ok) return Promise.resolve({ ok: false, message: b.message });
    return postJson(b.payload).then(function (res) {
      if (res.ok && refresh) {
        var cid = str(o.case_id);
        if (cid) refreshPanels(cid);
      }
      return res;
    });
  }

  function createSession(opts) { return createSessionCore(opts, true); }
  function appendSegment(opts) { return appendSegmentCore(opts, true); }

  function listSessions(opts) {
    var o = (opts && typeof opts === 'object') ? cloneShallow(opts) : {};
    var cid = str(o.case_id || lastCaseId).trim();
    if (!cid) return Promise.resolve({ ok: false, message: '缺少 case_id' });
    o.case_id = cid;
    return act('session.list', o);
  }

  function getSession(sessionId) {
    if (!str(sessionId).trim()) return Promise.resolve({ ok: false, message: '缺少 session_id' });
    return act('session.get', { session_id: str(sessionId).trim() });
  }

  function deleteSession(sessionId) {
    if (!str(sessionId).trim()) return Promise.resolve({ ok: false, message: '缺少 session_id' });
    return act('session.delete', { session_id: str(sessionId).trim() });
  }

  function summarize(sessionId, opts) {
    var o = (opts && typeof opts === 'object') ? cloneShallow(opts) : {};
    var sid = str(sessionId || o.session_id).trim();
    if (!sid) return Promise.resolve({ ok: false, message: '请先选择或新建询问会话' });
    o.session_id = sid;
    if (!o.case_id) o.case_id = lastCaseId;
    return act('session.summarize', o);
  }

  /* ================= ASR 复用（与 innov_host.js 同源：分片 WAV 16k → bridge 'asr' 或 POST /voice/asr） ================= */

  function resample16k(input, inRate) {
    if (!inRate || inRate === 16000) return input;
    var ratio = inRate / 16000;
    var outLen = Math.max(1, Math.floor(input.length / ratio));
    var out = new Float32Array(outLen);
    var i;
    for (i = 0; i < outLen; i++) {
      var pos = i * ratio, i0 = Math.floor(pos), i1 = Math.min(input.length - 1, i0 + 1), f = pos - i0;
      out[i] = input[i0] * (1 - f) + input[i1] * f;
    }
    return out;
  }

  function encodeWav(pcm) {
    var buf = new ArrayBuffer(44 + pcm.length * 2);
    var dv = new DataView(buf);
    function ws(o, s) { var i; for (i = 0; i < s.length; i++) dv.setUint8(o + i, s.charCodeAt(i)); }
    ws(0, 'RIFF'); dv.setUint32(4, 36 + pcm.length * 2, true); ws(8, 'WAVE'); ws(12, 'fmt ');
    dv.setUint32(16, 16, true); dv.setUint16(20, 1, true); dv.setUint16(22, 1, true);
    dv.setUint32(24, 16000, true); dv.setUint32(28, 32000, true); dv.setUint16(32, 2, true); dv.setUint16(34, 16, true);
    ws(36, 'data'); dv.setUint32(40, pcm.length * 2, true);
    var o = 44, i;
    for (i = 0; i < pcm.length; i++) {
      var s = Math.max(-1, Math.min(1, pcm[i]));
      dv.setInt16(o, s < 0 ? s * 0x8000 : s * 0x7FFF, true); o += 2;
    }
    return buf;
  }

  function b64Buf(buf) {
    var b = new Uint8Array(buf), s = '', i;
    for (i = 0; i < b.length; i += 0x8000) s += String.fromCharCode.apply(null, b.subarray(i, i + 0x8000));
    return btoa(s);
  }

  function fetchAsr(b64) {
    return fetch(apiBase() + '/voice/asr', {
      method: 'POST',
      headers: { 'Content-Type': 'application/json' },
      body: JSON.stringify({ audio: b64 })
    }).then(function (r) {
      return r.text().then(function (t) {
        var j = null;
        try { j = JSON.parse(t); } catch (e) {}
        if (r.status >= 200 && r.status < 300 && j && j.ok !== false) {
          var txt = str(j.text || j.transcript || '').trim();
          if (txt) return { ok: true, text: txt };
          return { ok: false, message: 'ASR 未返回文本（可能未检测到清晰语音）' };
        }
        return { ok: false, message: (j && (j.message || j.error)) || ('HTTP ' + r.status) };
      });
    }).catch(function (e) {
      return { ok: false, message: '语音识别服务不可达：' + (e && e.message ? e.message : String(e)) };
    });
  }

  /* 复用现有可用 ASR：优先桥接命令 bridge.call('asr', base64)，失败回退 HTTP POST /voice/asr {audio: base64} */
  function callAsr(b64) {
    return new Promise(function (resolve) {
      if (typeof bridge !== 'undefined' && bridge && typeof bridge.call === 'function') {
        try {
          Promise.resolve(bridge.call('asr', b64)).then(function (raw) {
            var t = String(raw == null ? '' : raw).trim();
            if (t && t.indexOf('ERR') !== 0) { resolve({ ok: true, text: t }); return; }
            fetchAsr(b64).then(resolve);
          }).catch(function () { fetchAsr(b64).then(resolve); });
        } catch (e) { fetchAsr(b64).then(resolve); }
      } else {
        fetchAsr(b64).then(resolve);
      }
    });
  }

  function downloadText(filename, text, mime) {
    try {
      var blob = new Blob([text], { type: (mime || 'text/plain') + ';charset=utf-8' });
      var a = document.createElement('a');
      a.href = URL.createObjectURL(blob);
      a.download = filename;
      document.body.appendChild(a);
      a.click();
      setTimeout(function () { try { URL.revokeObjectURL(a.href); a.remove(); } catch (e) {} }, 1200);
      return true;
    } catch (e) {
      return false;
    }
  }

  function copyText(text) {
    return new Promise(function (resolve) {
      if (typeof navigator !== 'undefined' && navigator.clipboard && navigator.clipboard.writeText) {
        navigator.clipboard.writeText(text).then(function () { resolve(true); }, function () { resolve(false); });
      } else resolve(false);
    }).then(function (ok) {
      if (ok) return true;
      try {
        var ta = document.createElement('textarea');
        ta.value = text;
        ta.style.position = 'fixed';
        ta.style.left = '-9999px';
        document.body.appendChild(ta);
        ta.select();
        var r = false;
        try { r = document.execCommand('copy'); } catch (e2) { r = false; }
        ta.remove();
        return r;
      } catch (e3) { return false; }
    });
  }

  /* ================= 面板 ================= */

  function attachCaseDetail(box, caseId) {
    if (!box || !caseId) return null;
    injectStyle();
    var cid = String(caseId);
    lastCaseId = cid;

    /* 幂等：已挂载则复用；切换案件时更新 caseId 并重新加载 */
    var existing = (typeof box.querySelector === 'function') ? box.querySelector('.atr-root') : null;
    if (existing && existing.__xzTranscript && existing.__xzTranscript.st) {
      var old = existing.__xzTranscript;
      if (String(old.st.caseId) !== cid) {
        old.stopRecording(true);
        old.st.caseId = cid;
        old.st.curId = '';
        old.st.sessions = [];
        old.st.session = null;
        old.st.segments = [];
        old.st.summary = null;
        try { existing.setAttribute('data-case', cid); } catch (e0) {}
        old.resetForCase();
      }
      return existing;
    }

    var root = el('div', 'atr-root');
    root.setAttribute('data-case', cid);
    var st = {
      disposed: false, caseId: cid, sessions: [], curId: '', session: null, segments: [],
      summary: null, busy: false, rec: null, recChunks: null, recStopping: false, asrChain: null
    };
    var panelEntry = { caseId: cid, disposed: false, reload: function () { return reloadAll(false); } };
    panels.push(panelEntry);

    /* ---------- 头部 ---------- */
    var head = el('div', 'atr-head');
    head.appendChild(el('b', 'atr-title', '询问实时同传记录（语音→字幕→会话摘要）'));
    head.appendChild(el('span', 'atr-sub', '询问/讯问实时转写字幕 · 会话与分段落库 · 大模型摘要辅助（需人工复核）'));
    var tools = el('div', 'atr-tools');
    var btnRefresh = el('button', 'atr-btn', '刷新');
    btnRefresh.type = 'button';
    tools.appendChild(btnRefresh);
    head.appendChild(tools);
    root.appendChild(head);
    root.appendChild(el('div', 'atr-hint',
      '录音分片经现有 ASR 转写为文字后作为新分段追加（source=asr）；ASR 不可用或失败会如实提示且不写入任何伪造文本；可随时切换说话人或改用「手动输入一行」追加（source=manual）。'));

    /* ---------- 会话区 ---------- */
    var sessCard = el('div', 'atr-card');
    var sessHead = el('div', 'atr-card-h');
    sessHead.appendChild(el('span', null, '询问会话'));
    sessCard.appendChild(sessHead);
    var rowNew = el('div', 'atr-row');
    var inpTitle = el('input', 'atr-input atr-titleinput');
    inpTitle.type = 'text';
    inpTitle.placeholder = '会话标题（可选）';
    inpTitle.maxLength = 60;
    var btnNew = el('button', 'atr-btn primary', '新建会话');
    btnNew.type = 'button';
    rowNew.appendChild(inpTitle);
    rowNew.appendChild(btnNew);
    sessCard.appendChild(rowNew);
    var rowSel = el('div', 'atr-row');
    var selSess = el('select', 'atr-select');
    selSess.style.flex = '1';
    selSess.style.minWidth = '200px';
    var btnDel = el('button', 'atr-btn danger', '删除当前会话');
    btnDel.type = 'button';
    rowSel.appendChild(el('span', 'atr-meta', '已有会话'));
    rowSel.appendChild(selSess);
    rowSel.appendChild(btnDel);
    sessCard.appendChild(rowSel);
    var sessMeta = el('div', 'atr-meta', '尚未选择会话');
    sessCard.appendChild(sessMeta);
    root.appendChild(sessCard);

    /* ---------- 记录区 ---------- */
    var recCard = el('div', 'atr-card');
    var recHead = el('div', 'atr-card-h');
    var dot = el('span', 'atr-dot');
    recHead.appendChild(dot);
    recHead.appendChild(el('span', null, '实时转写'));
    recCard.appendChild(recHead);
    var rowRec = el('div', 'atr-row');
    rowRec.appendChild(el('span', 'atr-meta', '说话人'));
    var selSpeaker = el('select', 'atr-select');
    var i;
    for (i = 0; i < SPEAKERS.length; i++) {
      var oi = el('option', null, SPEAKERS[i]);
      oi.value = SPEAKERS[i];
      selSpeaker.appendChild(oi);
    }
    selSpeaker.value = '被询问人';
    var btnRec = el('button', 'atr-btn rec', '开始录音转写');
    btnRec.type = 'button';
    rowRec.appendChild(selSpeaker);
    rowRec.appendChild(btnRec);
    var recStateEl = el('span', 'atr-meta', '未在录音');
    rowRec.appendChild(recStateEl);
    recCard.appendChild(rowRec);
    var rowManual = el('div', 'atr-row');
    var selManualSpeaker = el('select', 'atr-select');
    var mi;
    for (mi = 0; mi < SPEAKERS.length; mi++) {
      var om = el('option', null, SPEAKERS[mi]);
      om.value = SPEAKERS[mi];
      selManualSpeaker.appendChild(om);
    }
    selManualSpeaker.value = '办案人员';
    var inpManual = el('input', 'atr-input grow');
    inpManual.type = 'text';
    inpManual.placeholder = '手动输入一行询问/回答内容后点击追加';
    inpManual.maxLength = 2000;
    var btnAppend = el('button', 'atr-btn primary', '追加');
    btnAppend.type = 'button';
    rowManual.appendChild(el('span', 'atr-meta', '手动输入'));
    rowManual.appendChild(selManualSpeaker);
    rowManual.appendChild(inpManual);
    rowManual.appendChild(btnAppend);
    recCard.appendChild(rowManual);
    root.appendChild(recCard);

    /* ---------- 字幕区 ---------- */
    var subsBox = el('div', 'atr-subs');
    subsBox.appendChild(el('div', 'atr-empty', '暂未选择或新建会话；新建会话后，实时转写字幕将显示在这里。'));
    root.appendChild(subsBox);

    /* ---------- 摘要区 ---------- */
    var sumWrap = el('div', 'atr-summary');
    var sumActions = el('div', 'atr-actions');
    var btnSum = el('button', 'atr-btn primary', '生成摘要');
    btnSum.type = 'button';
    var btnCopyText = el('button', 'atr-btn', '复制文本');
    btnCopyText.type = 'button';
    var btnCopyMd = el('button', 'atr-btn', '复制 Markdown');
    btnCopyMd.type = 'button';
    var btnExpMd = el('button', 'atr-btn', '导出 .md');
    btnExpMd.type = 'button';
    var btnExpJson = el('button', 'atr-btn', '导出 JSON');
    btnExpJson.type = 'button';
    sumActions.appendChild(btnSum);
    sumActions.appendChild(btnCopyText);
    sumActions.appendChild(btnCopyMd);
    sumActions.appendChild(btnExpMd);
    sumActions.appendChild(btnExpJson);
    sumWrap.appendChild(sumActions);
    var sumBox = el('div');
    sumWrap.appendChild(sumBox);
    root.appendChild(sumWrap);

    /* ---------- 状态区 ---------- */
    var statusEl = el('div', 'atr-status', '');
    root.appendChild(statusEl);
    var errBox = el('div', 'atr-errbox', '');
    errBox.hidden = true;
    root.appendChild(errBox);

    function setStatus(m, k) {
      statusEl.textContent = m || '';
      statusEl.className = 'atr-status' + (k ? (' ' + k) : '');
    }
    function showError(m) {
      if (m) { errBox.textContent = m; errBox.hidden = false; }
      else { errBox.textContent = ''; errBox.hidden = true; }
    }

    /* ---------- 渲染 ---------- */
    function renderSessions() {
      clear(selSess);
      if (!st.sessions.length) {
        var o0 = el('option', null, '（暂无会话，请先新建）');
        o0.value = '';
        selSess.appendChild(o0);
        st.curId = '';
        renderSessionMeta();
        return;
      }
      var ok = false, j; j = 0;
      for (j = 0; j < st.sessions.length; j++) {
        var s = st.sessions[j];
        var opt = el('option', null,
          s.title + ' · ' + s.segment_count + ' 段' + (s.started_at ? (' · ' + formatTime(s.started_at)) : ''));
        opt.value = s.id;
        selSess.appendChild(opt);
        if (s.id === st.curId) ok = true;
      }
      if (!ok) st.curId = st.sessions[0].id;
      selSess.value = st.curId;
      renderSessionMeta();
    }

    function renderSessionMeta() {
      var s = st.session;
      if (!s || !s.id) {
        sessMeta.textContent = st.sessions.length ? '已选会话加载中…' : '尚未选择会话：请在上方输入标题后点击「新建会话」。';
        btnDel.disabled = !st.curId;
        btnSum.disabled = true;
        return;
      }
      clear(sessMeta);
      sessMeta.appendChild(el('span', null, '当前会话：'));
      var b = el('b', null, s.id);
      sessMeta.appendChild(b);
      sessMeta.appendChild(el('span', null,
        ' · 状态 ' + s.status + ' · 分段 ' + s.segment_count + ' 条 · 开始 ' + (formatTime(s.started_at) || '—')));
      btnDel.disabled = false;
      btnSum.disabled = st.busy;
    }

    function renderSubtitles() {
      clear(subsBox);
      if (!st.curId) {
        subsBox.appendChild(el('div', 'atr-empty', '暂未选择或新建会话；新建会话后，实时转写字幕将显示在这里。'));
        return;
      }
      if (!st.segments.length) {
        subsBox.appendChild(el('div', 'atr-empty', '当前会话暂无转写分段。点击「开始录音转写」（语音→文字）或使用「手动输入」追加第一条分段。'));
        return;
      }
      var list = sortSegments(st.segments), k;
      for (k = 0; k < list.length; k++) {
        var g = normalizeSegment(list[k]);
        var line = el('div', 'atr-subline');
        line.appendChild(el('span', 'atr-seq', '[' + g.seq + ']'));
        line.appendChild(el('span', 'atr-badge ' + speakerKey(g.speaker), g.speaker));
        line.appendChild(el('span', 'atr-time', formatTime(g.ts) || '—'));
        line.appendChild(el('span', 'atr-src', sourceLabel(g.source)));
        line.appendChild(el('span', 'atr-text', g.text));
        subsBox.appendChild(line);
      }
      subsBox.scrollTop = subsBox.scrollHeight;
    }

    function renderSummary() {
      clear(sumBox);
      var sum = st.summary;
      if (!sum) return;
      var card = el('div', 'atr-sumbox');
      var sh = el('div', 'atr-sumhead');
      sh.appendChild(el('b', null, '会话摘要'));
      sh.appendChild(el('span', 'atr-meta', '工具 transcript_summarize · 分段 ' + (sum.segment_count != null ? sum.segment_count : st.segments.length)));
      if (sum.requires_human_review) sh.appendChild(el('span', 'atr-review', '需人工复核'));
      card.appendChild(sh);
      card.appendChild(el('div', 'atr-sumtext', str(sum.summary || '（无摘要）')));
      if (sum.truncated) {
        card.appendChild(el('div', 'atr-hint',
          '提示：会话分段总长度超过提示词上限，本次摘要仅基于前 ' + (sum.included_segments != null ? sum.included_segments : '部分') + ' 条目分段。'));
      }
      var grid = el('div', 'atr-sumgrid');
      function col(title, items) {
        var c = el('div', 'atr-sumcol');
        c.appendChild(el('h4', null, title));
        if (items && items.length) {
          var ol = el('ol', 'atr-sumlist'), q;
          for (q = 0; q < items.length; q++) ol.appendChild(el('li', null, str(items[q])));
          c.appendChild(ol);
        } else c.appendChild(el('div', 'atr-empty', '（无）'));
        return c;
      }
      grid.appendChild(col('关键要点', Array.isArray(sum.key_points) ? sum.key_points : []));
      grid.appendChild(col('待核实问题', Array.isArray(sum.questions_to_verify) ? sum.questions_to_verify : []));
      card.appendChild(grid);
      var ss = Array.isArray(sum.speaker_stats) ? sum.speaker_stats : [];
      var stats = el('div', 'atr-stats');
      if (ss.length) {
        var w;
        for (w = 0; w < ss.length; w++) {
          var it = ss[w] || {};
          var chip = el('span', 'atr-stat', str(it.speaker || '未知') + '：' + (Number(it.segments) || 0) + ' 段');
          chip.appendChild(el('b', null, (Number(it.chars) || 0) + ' 字'));
          stats.appendChild(chip);
        }
      } else stats.appendChild(el('span', 'atr-meta', '（无说话人统计）'));
      card.appendChild(stats);
      card.appendChild(el('div', 'atr-hint', '本摘要由大模型基于真实转写分段辅助生成，仅作办案参考，须人工复核并核对原始转写。'));
      sumBox.appendChild(card);
    }

    /* ---------- 会话操作 ---------- */
    function loadSession(sid, keepSummary) {
      if (!sid) { st.session = null; st.segments = []; st.summary = keepSummary ? st.summary : null; renderSessionMeta(); renderSubtitles(); return Promise.resolve(); }
      setStatus('正在加载会话转写…', '');
      return getSession(sid).then(function (res) {
        if (st.disposed) return;
        if (String(st.curId) !== String(sid)) return;
        if (!res.ok) {
          showError('加载会话失败：' + explainError(res));
          setStatus('加载会话失败', 'err');
          return;
        }
        var d = res.data || {};
        st.session = normalizeSession(d.session);
        st.segments = (Array.isArray(d.segments) ? d.segments : []).map(normalizeSegment);
        if (d.truncated) setStatus('会话分段超过 2000 条，已仅显示前 2000 条。', '');
        if (!keepSummary) { st.summary = null; renderSummary(); }
        renderSessionMeta();
        renderSubtitles();
      });
    }

    function loadList(selectId) {
      var want = selectId || st.curId;
      return listSessions({ case_id: st.caseId }).then(function (res) {
        if (st.disposed) return null;
        if (!res.ok) {
          showError('会话列表加载失败：' + explainError(res));
          setStatus('会话列表加载失败', 'err');
          return null;
        }
        var arr = (res.data && Array.isArray(res.data.sessions)) ? res.data.sessions : [];
        st.sessions = arr.map(normalizeSession);
        if (want) st.curId = want;
        renderSessions();
        if (st.curId) return loadSession(st.curId, false);
        renderSubtitles();
        clear(sumBox);
        return null;
      });
    }

    function reloadAll(isRefresh) {
      if (!st.curId) return loadList('');
      return listSessions({ case_id: st.caseId }).then(function (res) {
        if (st.disposed) return;
        if (res.ok) {
          st.sessions = ((res.data && res.data.sessions) || []).map(normalizeSession);
          var found = false, j;
          for (j = 0; j < st.sessions.length; j++) if (st.sessions[j].id === st.curId) found = true;
          if (!found) st.curId = st.sessions.length ? st.sessions[0].id : '';
          renderSessions();
        }
        if (st.curId) {
          return loadSession(st.curId, true).then(function () {
            if (isRefresh) setStatus('已刷新', 'ok');
          });
        }
        st.session = null; st.segments = []; st.summary = null;
        renderSessionMeta(); renderSubtitles(); renderSummary();
        setStatus('已刷新', 'ok');
      });
    }

    function resetForCase() {
      clear(sumBox);
      showError('');
      setStatus('', '');
      st.recChunks = null;
      setRecIdle();
      loadList('');
    }

    /* ---------- 新建 / 切换 / 删除 ---------- */
    function doCreate() {
      if (st.busy) return;
      var title = str(inpTitle.value).trim();
      var b = buildCreatePayload({ case_id: st.caseId, title: title });
      if (!b.ok) { setStatus(b.message, 'err'); return; }
      st.busy = true;
      btnNew.disabled = true;
      stopRecording(true);
      showError('');
      setStatus('正在新建询问会话…', '');
      createSessionCore({ case_id: st.caseId, title: title }, false).then(function (res) {
        st.busy = false;
        btnNew.disabled = false;
        if (st.disposed) return;
        if (!res.ok) {
          showError('新建会话失败：' + explainError(res));
          setStatus('新建会话失败', 'err');
          return;
        }
        var s = normalizeSession(res.data && res.data.session);
        inpTitle.value = '';
        st.curId = s.id;
        st.session = s;
        st.segments = [];
        st.summary = null;
        renderSummary();
        renderSubtitles();
        setStatus('已新建会话：' + s.title + '（' + s.id + '）', 'ok');
        loadList(s.id);
      });
    }

    function doDelete() {
      if (!st.curId) { setStatus('没有可删除的会话', 'err'); return; }
      var s = st.session || {};
      var n = s.segment_count != null ? s.segment_count : st.segments.length;
      if (typeof window.confirm === 'function') {
        if (!window.confirm('确认删除会话「' + (s.title || st.curId) + '」及其 ' + n + ' 条转写分段？此操作不可恢复。')) return;
      }
      stopRecording(true);
      st.busy = true;
      btnDel.disabled = true;
      var sid = st.curId;
      deleteSession(sid).then(function (res) {
        st.busy = false;
        if (st.disposed) return;
        if (!res.ok) {
          btnDel.disabled = false;
          showError('删除会话失败：' + explainError(res));
          setStatus('删除会话失败', 'err');
          return;
        }
        var d = res.data || {};
        st.curId = '';
        st.session = null;
        st.segments = [];
        st.summary = null;
        renderSummary();
        renderSubtitles();
        setStatus('已删除会话：' + sid + '（删除分段 ' + (d.deleted_segments != null ? d.deleted_segments : '?') + ' 条）', 'ok');
        showError('');
        loadList('');
      });
    }

    /* ---------- 手动追加 ---------- */
    function doAppendManual() {
      if (!st.curId) { setStatus('尚未选择会话：请先新建会话', 'err'); return; }
      var b = buildAppendPayload({
        session_id: st.curId, case_id: st.caseId,
        speaker: selManualSpeaker.value, text: inpManual.value, source: 'manual'
      });
      if (!b.ok) { setStatus(b.message, 'err'); return; }
      btnAppend.disabled = true;
      setStatus('正在追加分段…', '');
      appendSegmentCore({
        session_id: st.curId, case_id: st.caseId,
        speaker: selManualSpeaker.value, text: inpManual.value, source: 'manual'
      }, false).then(function (res) {
        btnAppend.disabled = false;
        if (st.disposed) return;
        if (!res.ok) {
          showError('追加分段失败：' + explainError(res));
          setStatus('追加分段失败', 'err');
          return;
        }
        showError('');
        inpManual.value = '';
        applyAppended(res.data);
        setStatus('已追加分段（' + str(selManualSpeaker.value) + '）', 'ok');
      });
    }

    /* 把 segment.append 的返回并入当前会话并刷新（录音与手动共用） */
    function applyAppended(data) {
      if (!data) return;
      var seg = normalizeSegment(data.segment);
      var sess = data.session || {};
      var j, dup = false;
      for (j = 0; j < st.segments.length; j++) if (st.segments[j].id === seg.id) dup = true;
      if (!dup) st.segments.push(seg);
      st.segments = sortSegments(st.segments);
      /* 新增分段后旧摘要已过期：清除展示，避免误导出过期摘要 */
      if (st.summary) { st.summary = null; renderSummary(); }
      if (st.session && sess.segment_count != null) st.session.segment_count = Number(sess.segment_count) || st.session.segment_count;
      for (j = 0; j < st.sessions.length; j++) {
        if (st.sessions[j].id === st.curId && sess.segment_count != null) {
          st.sessions[j].segment_count = Number(sess.segment_count) || st.sessions[j].segment_count;
        }
      }
      renderSubtitles();
      renderSessionMeta();
      syncSelectLabels();
    }

    function syncSelectLabels() {
      /* 保持下拉选中项文字里的 segment_count 与真实值同步（不重建 select，避免打断交互） */
      var j;
      for (j = 0; j < selSess.options.length && j < st.sessions.length; j++) {
        var s = st.sessions[j];
        selSess.options[j].textContent = s.title + ' · ' + s.segment_count + ' 段' + (s.started_at ? (' · ' + formatTime(s.started_at)) : '');
        selSess.options[j].value = s.id;
      }
      selSess.value = st.curId;
    }

    /* ---------- 录音转写（浏览器麦克风分片 → ASR → 追加分段） ---------- */
    function setRecIdle() {
      btnRec.textContent = '开始录音转写';
      btnRec.className = 'atr-btn rec';
      dot.className = 'atr-dot';
      recStateEl.textContent = '未在录音';
    }
    function setRecOn() {
      btnRec.textContent = '停止录音转写';
      btnRec.className = 'atr-btn';
      dot.className = 'atr-dot on';
      recStateEl.textContent = '正在录音，讲话停顿后自动转写为一条分段…';
    }

    function newChunk(sr) {
      return { chunks: [], hasSpeech: false, lastLoud: 0, start: (typeof performance !== 'undefined' && performance.now) ? performance.now() : Date.now(), sr: sr };
    }

    function flushChunk(chunk) {
      if (!chunk || !chunk.hasSpeech || !chunk.chunks || !chunk.chunks.length) return;
      var total = 0, j;
      for (j = 0; j < chunk.chunks.length; j++) total += chunk.chunks[j].length;
      if (total < 1600) return;   /* 有效语音过短（<0.1s@16k）丢弃，不上传 */
      var merged = new Float32Array(total), off = 0;
      for (j = 0; j < chunk.chunks.length; j++) { merged.set(chunk.chunks[j], off); off += chunk.chunks[j].length; }
      var pcm16 = resample16k(merged, chunk.sr);
      var b64;
      try { b64 = b64Buf(encodeWav(pcm16)); } catch (e) { setStatus('音频编码失败：' + (e && e.message ? e.message : e), 'err'); return; }
      var sidAtFlush = st.curId;
      var spkAtFlush = selSpeaker.value || '未知';
      recStateEl.textContent = '正在识别语音…';
      st.asrChain = (st.asrChain || Promise.resolve()).then(function () {
        return callAsr(b64);
      }).then(function (r) {
        if (st.disposed) return null;
        if (!r || !r.ok) {
          var m = (r && r.message) ? r.message : '未知错误';
          setStatus('语音识别失败：' + m + '（本次录音未写入任何分段；可改用「手动输入」）', 'err');
          return null;
        }
        var txt = str(r.text).replace(/^\s+|\s+$/g, '');
        if (!txt) {
          setStatus('语音识别返回空文本，未写入分段。', '');
          return null;
        }
        if (!sidAtFlush || sidAtFlush !== st.curId) {
          setStatus('会话已切换，丢弃一条迟到的语音转写结果。', '');
          return null;
        }
        return appendSegmentCore({ session_id: sidAtFlush, case_id: st.caseId, speaker: spkAtFlush, text: txt, source: 'asr' }, false).then(function (res) {
          if (st.disposed) return null;
          if (!res.ok) {
            showError('追加语音转写分段失败：' + explainError(res));
            setStatus('语音转写分段写入失败', 'err');
            return null;
          }
          showError('');
          applyAppended(res.data);
          var seg = res.data && res.data.segment;
          setStatus('语音转写已追加：[' + (seg && seg.seq != null ? seg.seq : '?') + '] ' + spkAtFlush + ' · ' + clip(txt, 40), 'ok');
          if (st.rec) recStateEl.textContent = '正在录音，讲话停顿后自动转写为一条分段…';
          return null;
        });
      }).catch(function (e) {
        setStatus('语音转写流程异常：' + (e && e.message ? e.message : e), 'err');
      });
    }

    function stopRecording(silent) {
      if (!st.rec) return;
      var r = st.rec;
      var pending = st.recChunks;
      st.rec = null;
      st.recChunks = null;
      st.recStopping = true;
      try { r.node.disconnect(); } catch (e) {}
      try { r.src.disconnect(); } catch (e2) {}
      try { r.stream.getTracks().forEach(function (t) { t.stop(); }); } catch (e3) {}
      try { r.ctx.close(); } catch (e4) {}
      setRecIdle();
      if (!silent && pending) flushChunk(pending);
      if (silent) recStateEl.textContent = '未在录音';
    }

    function startRecording() {
      if (!st.curId) { setStatus('尚未选择会话：请先「新建会话」再开始录音转写', 'err'); return; }
      if (typeof navigator === 'undefined' || !navigator.mediaDevices || !navigator.mediaDevices.getUserMedia) {
        setStatus('当前环境不支持麦克风录音（navigator.mediaDevices 不可用）；请改用「手动输入」。', 'err');
        return;
      }
      var AC = window.AudioContext || window.webkitAudioContext;
      if (!AC) { setStatus('当前环境不支持音频采集（AudioContext 不可用）；请改用「手动输入」。', 'err'); return; }
      showError('');
      setStatus('正在请求麦克风权限…', '');
      navigator.mediaDevices.getUserMedia({ audio: { channelCount: 1, echoCancellation: true, noiseSuppression: true, autoGainControl: true } }).then(function (stream) {
        if (st.disposed) { try { stream.getTracks().forEach(function (t) { t.stop(); }); } catch (e0) {} return; }
        var ctx = new AC();
        var src = ctx.createMediaStreamSource(stream);
        var node = ctx.createScriptProcessor(4096, 1, 1);
        var rec = { stream: stream, ctx: ctx, src: src, node: node, sr: ctx.sampleRate };
        var chunk = newChunk(ctx.sampleRate);
        st.rec = rec;
        st.recChunks = chunk;
        st.recStopping = false;
        /* 简易语音活动检测：连续停顿 >900ms 或单段 >12s 时切分并上传 ASR */
        node.onaudioprocess = function (ev) {
          if (!st.rec || st.rec !== rec) return;
          var d = ev.inputBuffer.getChannelData(0);
          var cp = new Float32Array(d.length);
          cp.set(d);
          var cur = st.recChunks;
          if (!cur) return;
          cur.chunks.push(cp);
          var sum = 0, k;
          for (k = 0; k < d.length; k++) sum += d[k] * d[k];
          var rms = Math.sqrt(sum / d.length);
          var now = (typeof performance !== 'undefined' && performance.now) ? performance.now() : Date.now();
          if (rms > 0.012) { cur.hasSpeech = true; cur.lastLoud = now; }
          if (cur.hasSpeech && cur.lastLoud && now - cur.lastLoud > 900 && cur.chunks.length > 6) {
            st.recChunks = newChunk(rec.sr);
            flushChunk(cur);
          } else if (now - cur.start > 12000) {
            st.recChunks = newChunk(rec.sr);
            flushChunk(cur);
          }
        };
        src.connect(node);
        node.connect(ctx.destination);
        setRecOn();
        setStatus('录音已开始：说话停顿后会自动转写为一条分段（source=asr）。', 'ok');
      }).catch(function (e) {
        setStatus('无法开启麦克风：' + (e && e.message ? e.message : e) + '；请检查系统麦克风权限，或改用「手动输入」。', 'err');
      });
    }

    function toggleRecording() {
      if (st.rec) { stopRecording(false); setStatus('录音已停止，正在处理剩余片段…', ''); }
      else startRecording();
    }

    /* ---------- 摘要 ---------- */
    function doSummarize() {
      if (!st.curId) { setStatus('尚未选择会话：请先新建会话或录入分段', 'err'); return; }
      if (st.busy) return;
      if (st.rec) stopRecording(true);
      st.busy = true;
      btnSum.disabled = true;
      btnSum.textContent = '摘要生成中…';
      showError('');
      setStatus('正在调用大模型生成会话摘要（仅基于当前会话真实分段）…', '');
      var sid = st.curId;
      summarize(sid, { case_id: st.caseId }).then(function (res) {
        st.busy = false;
        btnSum.textContent = '生成摘要';
        btnSum.disabled = false;
        if (st.disposed) return;
        if (String(st.curId) !== String(sid)) return;
        if (!res.ok) {
          st.summary = null;
          renderSummary();
          var em = explainError(res);
          showError('生成摘要失败：' + em);
          setStatus('生成摘要失败：' + em, 'err');
          return;
        }
        st.summary = res.data || null;
        renderSummary();
        if (st.summary && st.summary.llm_called === false) setStatus('该会话暂无分段，未调用大模型：' + str(st.summary.summary), '');
        else setStatus('摘要已生成（分段 ' + (st.summary && st.summary.segment_count != null ? st.summary.segment_count : '?') + ' 条；需人工复核）。', 'ok');
      });
    }

    /* ---------- 复制 / 导出 ---------- */
    function currentSum() { return st.summary && typeof st.summary === 'object' ? st.summary : null; }

    function doCopyText() {
      if (!st.curId || !st.session) { setStatus('暂无可复制的转写内容', 'err'); return; }
      var txt = formatDialogueText(st.session, st.segments);
      copyText(txt).then(function (ok) {
        setStatus(ok ? '已复制纯文本（' + st.segments.length + ' 条分段）' : '复制失败：浏览器不支持剪贴板，请改用「导出 .md / 导出 JSON」。', ok ? 'ok' : 'err');
      });
    }
    function doCopyMd() {
      if (!st.curId || !st.session) { setStatus('暂无可复制的转写内容', 'err'); return; }
      var md = formatMarkdown(st.session, st.segments, currentSum(), new Date().toISOString());
      copyText(md).then(function (ok) {
        setStatus(ok ? '已复制 Markdown（' + st.segments.length + ' 条分段）' : '复制失败：浏览器不支持剪贴板，请改用「导出 .md」。', ok ? 'ok' : 'err');
      });
    }
    function doExport(kind) {
      if (!st.curId || !st.session) { setStatus('暂无可导出的转写内容', 'err'); return; }
      var now = new Date().toISOString();
      var id = safeName(st.curId);
      if (kind === 'json') {
        var js = formatExportJson(st.session, st.segments, currentSum(), now);
        var fn = 'transcript_' + id + '_' + stamp() + '.json';
        var ok1 = downloadText(fn, js, 'application/json');
        setStatus(ok1 ? ('已导出 JSON：' + fn + '（' + st.segments.length + ' 条分段）') : '导出 JSON 失败：浏览器不支持下载。', ok1 ? 'ok' : 'err');
      } else {
        var md2 = formatMarkdown(st.session, st.segments, currentSum(), now);
        var fn2 = 'transcript_' + id + '_' + stamp() + '.md';
        var ok2 = downloadText(fn2, md2, 'text/markdown');
        setStatus(ok2 ? ('已导出 Markdown：' + fn2 + '（' + st.segments.length + ' 条分段）') : '导出 Markdown 失败：浏览器不支持下载。', ok2 ? 'ok' : 'err');
      }
    }

    /* ---------- 事件绑定 ---------- */
    btnRefresh.onclick = function () { reloadAll(true); };
    btnNew.onclick = function () { doCreate(); };
    inpTitle.onkeydown = function (ev) { if (ev && ev.key === 'Enter') doCreate(); };
    selSess.onchange = function () {
      var v = selSess.value;
      if (!v || v === st.curId) return;
      stopRecording(true);
      st.curId = v;
      st.summary = null;
      renderSummary();
      renderSessionMeta();
      setStatus('正在切换会话…', '');
      loadSession(v, false);
    };
    btnDel.onclick = function () { doDelete(); };
    btnAppend.onclick = function () { doAppendManual(); };
    inpManual.onkeydown = function (ev) { if (ev && ev.key === 'Enter') doAppendManual(); };
    btnRec.onclick = function () { toggleRecording(); };
    btnSum.onclick = function () { doSummarize(); };
    btnCopyText.onclick = function () { doCopyText(); };
    btnCopyMd.onclick = function () { doCopyMd(); };
    btnExpMd.onclick = function () { doExport('md'); };
    btnExpJson.onclick = function () { doExport('json'); };

    root.__xzTranscript = {
      st: st,
      reload: reloadAll,
      resetForCase: resetForCase,
      stopRecording: stopRecording
    };
    box.appendChild(root);
    if (typeof xregisterDetailCleanup === 'function') {
      xregisterDetailCleanup(function () {
        try { stopRecording(true); } catch (e) {}
        st.disposed = true;
        panelEntry.disposed = true;
      });
    }
    reloadAll(false);
    return root;
  }

  var api = {
    attachCaseDetail: attachCaseDetail,
    createSession: createSession,
    appendSegment: appendSegment,
    listSessions: listSessions,
    getSession: getSession,
    deleteSession: deleteSession,
    summarize: summarize,
    state: function () { return { stylesInjected: injected, panels: panels.length, lastCaseId: lastCaseId }; },
    /* 纯逻辑（供 Node 自测与其它脚本复用） */
    _core: {
      SPEAKERS: SPEAKERS,
      SOURCE_LABEL: SOURCE_LABEL,
      SEG_TEXT_MAX_BYTES: SEG_TEXT_MAX_BYTES,
      utf8ByteLen: utf8ByteLen,
      speakerKey: speakerKey,
      speakerLabel: speakerLabel,
      sourceLabel: sourceLabel,
      normalizeSegment: normalizeSegment,
      normalizeSession: normalizeSession,
      sortSegments: sortSegments,
      formatTime: formatTime,
      validateManualInput: validateManualInput,
      buildCreatePayload: buildCreatePayload,
      buildAppendPayload: buildAppendPayload,
      formatSegmentLine: formatSegmentLine,
      formatDialogueText: formatDialogueText,
      formatSummaryMarkdown: formatSummaryMarkdown,
      formatMarkdown: formatMarkdown,
      formatExportJson: formatExportJson,
      escapeMd: escapeMd,
      safeName: safeName,
      explainError: explainError,
      _postJson: postJson,
      _setLastCaseForTest: function (cid) { lastCaseId = str(cid); }
    }
  };
  if (typeof window !== 'undefined') window.XzTranscript = api;
  if (typeof module !== 'undefined' && module.exports) module.exports = api;
})();
