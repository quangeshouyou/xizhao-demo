/* innov_voiceask.js - 犀照「语音查案 · 全双工」前端面板
 * 挂载：案件详情 → window.XZVoiceAsk.attachCaseDetail(box, caseId)（幂等）
 * 链路：点击“语音提问”录音（AudioContext 采集 → 16k 单声道 WAV base64）→ 再点结束
 *       → ASR（优先 bridge.call('asr', b64)，失败回退 POST /voice/asr {audio: base64}）
 *       → POST (window.__xzApiBase || 'http://127.0.0.1:8766') + '/ask/case'（{case_id, question, history?}）
 *       → 回答上屏（大字/可滚动）+ 可核对引用卡片 + insufficient 警示 + followups
 *       → 回答由豆包 Seeduplex 全双工实时语音说出：window.XZDuplexVoice.speak(answer)（不使用语音合成）
 *       → 失败/未配置如实提示真实原因，不伪造成功、不退回语音合成
 * 自由全双工对话：startDuplex()/stopDuplex() 调用 XZDuplexVoice.start()/stop()；字幕尝试读取
 *       voice.js 的全局实时文本缓冲（cUserBuf/cAsstBuf），读不到则明确标注“字幕不可用”，不改 voice.js。
 * 对外接口（window.XZVoiceAsk）：
 *   ask(text, opts) -> Promise<规范化结果>          仅调用 /ask/case（不播报）
 *   askByVoice(text, opts) -> Promise<结果>          文本提问 → /ask/case → 全双工说出回答（textOnly 可关）
 *   startRaiseMic(opts) / stopAndAsk(opts)           录音 → ASR → /ask/case → 全双工说出回答
 *   startDuplex(opts) / stopDuplex(opts)             自由全双工实时语音对话
 *   speakAnswer(text) -> Promise<{ok,error}>         用全双工实时语音说出文本
 *   attachCaseDetail(box, caseId)                    幂等面板
 *   _core                                            纯逻辑（buildAskPayload/splitAnswerForSpeech/normalizeResult 等），Node 可测
 * 安全：所有动态文本一律 textContent 渲染，不拼接 HTML；ES5 / IIFE；不修改任何其它文件。
 */
(function () {
  'use strict';
  var G = (typeof window !== 'undefined') ? window : (typeof globalThis !== 'undefined' ? globalThis : {});
  if (G.XZVoiceAsk && G.XZVoiceAsk.attachCaseDetail) return;

  var STYLE_ID = 'xzVoiceAskStyle';
  var injected = false;
  var API_BASE_DEFAULT = 'http://127.0.0.1:8766';
  var MAX_HISTORY = 6;          /* 传给 /ask/case 的 history 最多 6 条消息（沿用 caseqa 契约） */
  var HISTORY_CLIP = 380;
  var MAX_TURNS = 5;            /* 面板保留最近 5 条问答 */
  var MAX_LIMIT = 12;
  var SPEECH_PARA_MAX = 120;    /* 播报段落 ≤ 120 字 */
  var ANSWER_EMPTY = '尚无回答：点击“语音提问”说话提问，或在下方输入问题后发送。';

  var TYPE_LABEL = {
    case: '案件', evidence: '证据', document: '文书', deadline: '期限', world: '现场世界',
    annotation: '现场锚点', clue: '线索', issue: '问题', memory: '记忆', conflict: '矛盾',
    person: '人员', property: '财物', event: '事件', finding: '巡检发现', report: '询问报告'
  };
  var TYPE_CLS = {
    case: 'info', evidence: 'ok', document: 'warn', deadline: 'err', world: 'info',
    annotation: 'ok', clue: 'warn', issue: 'err', memory: 'muted', conflict: 'err',
    person: 'info', property: 'warn', event: 'info', finding: 'warn', report: 'muted'
  };

  /* ---------- 基础工具 ---------- */
  function isArr(v) { return Object.prototype.toString.call(v) === '[object Array]'; }
  function str(v) { return v == null ? '' : String(v); }
  function trim(s) { return str(s).replace(/^\s+|\s+$/g, ''); }
  function clip(s, n) { s = str(s); return s.length > n ? s.slice(0, n) + '…' : s; }
  function errMsg(e) { return (e && e.message) ? String(e.message) : String(e == null ? '未知错误' : e); }
  function nowMs() {
    try { if (typeof performance !== 'undefined' && performance && typeof performance.now === 'function') return performance.now(); } catch (e) {}
    return Date.now();
  }
  function apiBase() { return G.__xzApiBase || API_BASE_DEFAULT; }
  function getDoc() {
    try { if (typeof document !== 'undefined' && document) return document; } catch (e) {}
    try { return G.document || null; } catch (e2) { return null; }
  }
  function getBridge() {
    try { if (G.bridge && typeof G.bridge.call === 'function') return G.bridge; } catch (e0) {}
    try { if (typeof bridge !== 'undefined' && bridge && typeof bridge.call === 'function') return bridge; } catch (e1) {}
    return null;
  }
  function getFetch() {
    try { if (G && typeof G.fetch === 'function') return G.fetch; } catch (e0) {}
    try { if (typeof fetch === 'function') return fetch; } catch (e1) {}
    return null;
  }
  function getNav() {
    try { if (G.navigator && G.navigator.mediaDevices) return G.navigator; } catch (e0) {}
    try { if (typeof navigator !== 'undefined' && navigator && navigator.mediaDevices) return navigator; } catch (e1) {}
    try { if (G.navigator) return G.navigator; } catch (e2) {}
    try { if (typeof navigator !== 'undefined') return navigator; } catch (e3) {}
    return null;
  }
  function getDuplex() {
    try { return G.XZDuplexVoice || null; } catch (e) { return null; }
  }
  function duplexAvailable() {
    var DV = getDuplex();
    return !!(DV && typeof DV.speak === 'function' && typeof DV.start === 'function');
  }
  function isDuplexActive() {
    var DV = getDuplex();
    try { return !!(DV && typeof DV.isActive === 'function' && DV.isActive()); } catch (e) { return false; }
  }
  /* 读取 voice.js 顶层 let 实时文本缓冲（经典脚本共享全局词法环境；读不到就返回 ok:false，绝不编造） */
  function readVoiceBufs() {
    try {
      if (typeof cUserBuf !== 'undefined' && typeof cAsstBuf !== 'undefined') {
        return { ok: true, user: str(cUserBuf), asst: str(cAsstBuf) };
      }
    } catch (e) {}
    return { ok: false, user: '', asst: '' };
  }
  function typeLabel(t) {
    var k = str(t);
    return TYPE_LABEL[k] ? TYPE_LABEL[k] : (k || '条目');
  }
  function typeCls(t) {
    var k = str(t);
    return TYPE_CLS[k] || 'muted';
  }
  function strArr(v, maxN) {
    var out = [];
    if (!isArr(v)) return out;
    for (var i = 0; i < v.length; i++) {
      if (typeof v[i] === 'string' && trim(v[i])) {
        out.push(trim(v[i]));
        if (maxN && out.length >= maxN) break;
      }
    }
    return out;
  }
  function emit(opts, stage, extra) {
    if (opts && typeof opts.onStage === 'function') {
      try { opts.onStage(stage, extra); } catch (e) {}
    }
  }

  /* ---------- 纯逻辑（_core） ---------- */

  /* 规范化 history：只保留 user/assistant 非空文本；单条截断、最多最近 6 条（保持时间顺序） */
  function clipHistory(history) {
    var arr = isArr(history) ? history : [];
    var msgs = [];
    var total = 0;
    var i, it, role, content;
    for (i = arr.length - 1; i >= 0 && msgs.length < MAX_HISTORY; i--) {
      it = arr[i];
      if (!it || typeof it !== 'object') continue;
      role = str(it.role);
      content = trim(it.content);
      if (role !== 'user' && role !== 'assistant') continue;
      if (!content) continue;
      if (content.length > HISTORY_CLIP) content = content.slice(0, HISTORY_CLIP);
      if (total + content.length > 2200) break;
      total += content.length;
      msgs.push({ role: role, content: content });
    }
    var out = [];
    for (i = msgs.length - 1; i >= 0; i--) out.push(msgs[i]);
    return out;
  }

  /* 面板问答轮次（[{q,a}]）→ /ask/case 的 history 消息数组 */
  function historyMessages(turns) {
    var arr = isArr(turns) ? turns : [];
    var msgs = [];
    for (var i = 0; i < arr.length; i++) {
      var t = arr[i];
      if (!t || typeof t !== 'object') continue;
      if (trim(t.q)) msgs.push({ role: 'user', content: trim(t.q) });
      if (trim(t.a)) msgs.push({ role: 'assistant', content: trim(t.a) });
    }
    return clipHistory(msgs);
  }

  /* 追加一条问答轮次，保留最近 MAX_TURNS 条；返回新数组 */
  function pushTurn(history, turn) {
    var arr = isArr(history) ? history.slice() : [];
    arr.push({ q: str(turn && turn.q), a: str(turn && turn.a) });
    while (arr.length > MAX_TURNS) arr.shift();
    return arr;
  }

  /* 构造 /ask/case 请求体：{ case_id, question, limit?, history? }（与 innov_caseqa.js 契约一致） */
  function buildAskPayload(question, opts) {
    opts = opts || {};
    var payload = {
      case_id: trim(opts.caseId != null ? opts.caseId : opts.case_id),
      question: trim(question)
    };
    var lim = opts.limit != null ? parseInt(opts.limit, 10) : 6;
    if (isNaN(lim) || lim < 1) lim = 6;
    if (lim > MAX_LIMIT) lim = MAX_LIMIT;
    payload.limit = lim;
    var hist = clipHistory(opts.history);
    if (hist.length) payload.history = hist;
    return payload;
  }

  /* citations 规范化：过滤非法/重复条目，字段保持契约 */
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
      var ty = trim(c.type) || 'item';
      out.push({
        ref_id: ref,
        type: ty,
        title: trim(c.title) || ref,
        snippet: str(c.snippet),
        quote: str(c.quote)
      });
      if (out.length >= MAX_LIMIT) break;
    }
    return out;
  }

  /* 规范化 /ask/case 后端响应（缺省字段补安全默认值，不伪造） */
  function normalizeResult(d) {
    if (!d || typeof d !== 'object') {
      return { ok: false, tool: 'case_qa', code: 'BAD_RESPONSE', message: '后端未返回有效结果。' };
    }
    if (d.ok === false) {
      return {
        ok: false,
        tool: str(d.tool || 'case_qa'),
        code: str(d.code || 'ERROR'),
        message: str(d.message || d.error || '案件问答失败')
      };
    }
    return {
      ok: true,
      tool: str(d.tool || 'case_qa'),
      case_id: str(d.case_id),
      question: str(d.question),
      answer: str(d.answer),
      citations: normalizeCitations(d.citations),
      followups: strArr(d.followups, 5),
      insufficient: d.insufficient === true,
      summary: str(d.summary),
      requires_human_review: d.requires_human_review !== false
    };
  }

  /* 超长句（> maxLen）先按次级标点切，仍超长再按 maxLen 硬切 */
  function splitLongPiece(piece, maxLen) {
    var out = [];
    var s = trim(piece);
    if (!s) return out;
    if (s.length <= maxLen) { out.push(s); return out; }
    var parts = s.match(/[^，,、：:]+[，,、：:]?/g) || [s];
    var cur = '';
    for (var i = 0; i < parts.length; i++) {
      var p = parts[i];
      if (!p) continue;
      if (p.length > maxLen) {
        if (trim(cur)) { out.push(trim(cur)); cur = ''; }
        for (var k = 0; k < p.length; k += maxLen) {
          var seg = trim(p.slice(k, k + maxLen));
          if (seg) out.push(seg);
        }
        continue;
      }
      if (cur && (cur.length + p.length) > maxLen) { out.push(trim(cur)); cur = ''; }
      cur += p;
    }
    if (trim(cur)) out.push(trim(cur));
    return out;
  }

  /* 按句切成 ≤ maxLen（默认 120）字段落，供全双工实时语音逐段读出 */
  function splitAnswerForSpeech(answer, maxLen) {
    var lim = parseInt(maxLen, 10);
    if (isNaN(lim) || lim < 20) lim = SPEECH_PARA_MAX;
    var s = str(answer).replace(/\r\n?/g, '\n').replace(/[ \t]+/g, ' ').replace(/\n{2,}/g, '\n');
    s = trim(s);
    if (!s) return [];
    var raw = s.match(/[^。！？!?；;\n]+[。！？!?；;\n]*/g) || [s];
    var chunks = [];
    var cur = '';
    var i, j, sen, pieces, p;
    for (i = 0; i < raw.length; i++) {
      sen = trim(raw[i]);
      if (!sen) continue;
      pieces = sen.length > lim ? splitLongPiece(sen, lim) : [sen];
      for (j = 0; j < pieces.length; j++) {
        p = pieces[j];
        if (!p) continue;
        if (cur && (cur.length + p.length) > lim) { chunks.push(trim(cur)); cur = ''; }
        cur += p;
      }
    }
    if (trim(cur)) chunks.push(trim(cur));
    /* 最终保护：逐条保证 ≤ lim、非空 */
    var out = [];
    for (i = 0; i < chunks.length; i++) {
      var t = trim(chunks[i]);
      if (!t) continue;
      if (t.length <= lim) { out.push(t); continue; }
      for (j = 0; j < t.length; j += lim) {
        var q = trim(t.slice(j, j + lim));
        if (q) out.push(q);
      }
    }
    return out;
  }

  /* ---------- 音频编码（与 innov_transcript.js 同源：16k 单声道 WAV） ---------- */
  function resample16k(input, inRate) {
    if (!inRate || inRate === 16000) return input;
    var ratio = inRate / 16000;
    var outLen = Math.max(1, Math.floor(input.length / ratio));
    var out = new Float32Array(outLen);
    for (var i = 0; i < outLen; i++) {
      var pos = i * ratio, i0 = Math.floor(pos), i1 = Math.min(input.length - 1, i0 + 1), f = pos - i0;
      out[i] = input[i0] * (1 - f) + input[i1] * f;
    }
    return out;
  }

  function encodeWav(pcm) {
    var buf = new ArrayBuffer(44 + pcm.length * 2);
    var dv = new DataView(buf);
    function ws(o, s) { for (var i = 0; i < s.length; i++) dv.setUint8(o + i, s.charCodeAt(i)); }
    ws(0, 'RIFF'); dv.setUint32(4, 36 + pcm.length * 2, true); ws(8, 'WAVE'); ws(12, 'fmt ');
    dv.setUint32(16, 16, true); dv.setUint16(20, 1, true); dv.setUint16(22, 1, true);
    dv.setUint32(24, 16000, true); dv.setUint32(28, 32000, true); dv.setUint16(32, 2, true); dv.setUint16(34, 16, true);
    ws(36, 'data'); dv.setUint32(40, pcm.length * 2, true);
    var o = 44;
    for (var i = 0; i < pcm.length; i++) {
      var s = Math.max(-1, Math.min(1, pcm[i]));
      dv.setInt16(o, s < 0 ? s * 0x8000 : s * 0x7FFF, true);
      o += 2;
    }
    return buf;
  }

  function b64Buf(buf) {
    var b = new Uint8Array(buf), s = '';
    for (var i = 0; i < b.length; i += 0x8000) {
      s += String.fromCharCode.apply(null, b.subarray(i, i + 0x8000));
    }
    var fn = (typeof btoa === 'function') ? btoa : G.btoa;
    return fn(s);
  }

  /* ---------- ASR：优先桥接 bridge.call('asr', b64)，失败回退 POST /voice/asr {audio: base64} ---------- */
  function fetchAsr(b64) {
    return new Promise(function (resolve) {
      var f = getFetch();
      if (!f) { resolve({ ok: false, message: '当前环境不支持 HTTP 请求（fetch 不可用）' }); return; }
      var url = String(apiBase()).replace(/\/+$/, '') + '/voice/asr';
      var p;
      try {
        p = f(url, { method: 'POST', headers: { 'Content-Type': 'application/json' }, body: JSON.stringify({ audio: b64 }) });
      } catch (e0) { resolve({ ok: false, message: '语音识别服务不可达：' + errMsg(e0) }); return; }
      Promise.resolve(p).then(function (r) {
        return Promise.resolve(r.text()).then(function (t) {
          var j = null;
          try { j = JSON.parse(t); } catch (e1) {}
          if (r.status >= 200 && r.status < 300 && j && j.ok !== false) {
            var txt = trim(j.text || j.transcript || '');
            if (txt) { resolve({ ok: true, text: txt }); return; }
            resolve({ ok: false, message: 'ASR 未返回文本（可能未检测到清晰语音）' });
            return;
          }
          resolve({ ok: false, message: (j && (j.message || j.error)) || ('HTTP ' + r.status) });
        });
      }).catch(function (e2) {
        resolve({ ok: false, message: '语音识别服务不可达：' + errMsg(e2) });
      });
    });
  }

  function callAsr(b64) {
    return new Promise(function (resolve) {
      var br = getBridge();
      if (br) {
        try {
          Promise.resolve(br.call('asr', b64)).then(function (raw) {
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

  /* ---------- /ask/case 请求 ---------- */
  function postAsk(payload) {
    return new Promise(function (resolve, reject) {
      var url = String(apiBase()).replace(/\/+$/, '') + '/ask/case';
      var body;
      try { body = JSON.stringify(payload); }
      catch (e0) { reject(new Error('请求序列化失败：' + errMsg(e0))); return; }
      var settled = false;
      function ok(o) { if (!settled) { settled = true; resolve(o); } }
      function fail(m) { if (!settled) { settled = true; reject(new Error(m)); } }
      var f = getFetch();
      if (f) {
        var p;
        try {
          p = f(url, { method: 'POST', headers: { 'Content-Type': 'application/json' }, body: body });
        } catch (eA) { fail('请求失败：' + errMsg(eA)); return; }
        Promise.resolve(p).then(function (res) {
          return Promise.resolve(res.text()).then(function (txt) {
            var o = null;
            try { o = JSON.parse(txt); } catch (e1) { o = null; }
            if (!res.ok) {
              var msg = (o && (o.message || o.error)) ? (o.message || o.error) : clip(txt, 200);
              fail('HTTP ' + res.status + '：' + msg);
              return;
            }
            if (!o || typeof o !== 'object') { fail('后端返回不是合法 JSON：' + clip(txt, 200)); return; }
            ok(o);
          });
        }).catch(function (err) {
          fail('请求失败：' + errMsg(err));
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
              fail('HTTP ' + xhr.status + '：' + msg);
              return;
            }
            if (!o || typeof o !== 'object') { fail('后端返回不是合法 JSON：' + clip(txt, 200)); return; }
            ok(o);
          };
          xhr.onerror = function () { fail('网络错误：无法连接 ' + url); };
          xhr.send(body);
        } catch (e3) {
          fail('请求失败：' + errMsg(e3));
        }
      }
    });
  }

  var lastCaseId = '';

  /* 仅调用 /ask/case 并规范化，Promise 永不 reject（网络错误也转成 {ok:false,code,message}） */
  function ask(question, opts) {
    opts = opts || {};
    var payload = buildAskPayload(question, opts);
    if (!payload.case_id) {
      return Promise.resolve({
        ok: false, tool: 'case_qa', code: 'NO_CASE',
        message: '尚未绑定案件：请先 attachCaseDetail(box, caseId) 或传入 opts.caseId'
      });
    }
    if (!payload.question) {
      return Promise.resolve({ ok: false, tool: 'case_qa', code: 'EMPTY_QUESTION', message: '请输入问题。' });
    }
    return postAsk(payload).then(normalizeResult, function (err) {
      return { ok: false, tool: 'case_qa', code: 'NETWORK', message: errMsg(err) };
    });
  }

  /* ---------- 全双工实时语音播报（XZDuplexVoice.speak，非语音合成） ---------- */
  function speakAnswer(answer, opts) {
    var paras = splitAnswerForSpeech(answer);
    if (!paras.length) return Promise.resolve({ ok: false, error: '回答为空，无可播报文字' });
    var DV = getDuplex();
    if (!DV || typeof DV.speak !== 'function') {
      return Promise.resolve({ ok: false, error: '未配置豆包语音/全双工不可用（XZDuplexVoice 未加载）' });
    }
    var text = paras.join('\n');
    try {
      return Promise.resolve(DV.speak(text, opts)).then(function (r) {
        if (r && r.ok === false) {
          return { ok: false, error: r.error ? String(r.error) : '全双工实时语音播报失败' };
        }
        return { ok: true, error: '' };
      }).catch(function (e) {
        return { ok: false, error: '全双工实时语音播报失败：' + errMsg(e) };
      });
    } catch (e2) {
      return Promise.resolve({ ok: false, error: '全双工实时语音播报失败：' + errMsg(e2) });
    }
  }

  /* 完整问答流程：/ask/case →（非仅文字模式）全双工说出回答；返回带 spoken/speak_error 的结果 */
  function askFlow(question, opts) {
    opts = opts || {};
    emit(opts, 'asking');
    return ask(question, opts).then(function (d) {
      if (!d.ok) {
        d.stage = d.stage || 'ask';
        emit(opts, 'done');
        return d;
      }
      if (opts.textOnly === true) {
        d.spoken = false;
        d.speak_error = '';
        d.stage = 'done';
        emit(opts, 'done');
        return d;
      }
      emit(opts, 'speaking');
      return speakAnswer(d.answer, opts).then(function (sp) {
        d.spoken = !!sp.ok;
        d.speak_error = sp.error || '';
        d.stage = sp.ok ? 'spoken' : 'speak_failed';
        emit(opts, 'done');
        return d;
      });
    });
  }

  /* askByVoice(text, opts)：传入文本则走完整问答+语音播报；未传文本如实提示先录音 */
  function askByVoice(textOrMode, opts) {
    opts = opts || {};
    if (typeof textOrMode === 'string') return askFlow(textOrMode, opts);
    return Promise.resolve({
      ok: false, stage: 'input', tool: 'case_qa', code: 'NEED_TEXT',
      message: '未提供提问文本：请先点击“语音提问”录音并由 stopAndAsk() 转写提交，或直接传入问题文本'
    });
  }

  /* ---------- 自由全双工实时语音对话（XZDuplexVoice.start/stop） ---------- */
  function startDuplex(opts) {
    opts = opts || {};
    var DV = getDuplex();
    if (!DV || typeof DV.start !== 'function') {
      var er = '未配置豆包语音/全双工不可用（XZDuplexVoice 未加载）';
      emit(opts, 'duplex_failed', { error: er });
      return Promise.resolve({ ok: false, error: er });
    }
    emit(opts, 'duplex_starting');
    try {
      return Promise.resolve(DV.start()).then(function (r) {
        if (r && r.ok === false) {
          var e1 = r.error ? String(r.error) : '全双工实时语音启动失败';
          emit(opts, 'duplex_failed', { error: e1 });
          return { ok: false, error: e1 };
        }
        emit(opts, 'duplex_started');
        return { ok: true, error: '' };
      }).catch(function (e) {
        var e2 = '全双工实时语音启动失败：' + errMsg(e);
        emit(opts, 'duplex_failed', { error: e2 });
        return { ok: false, error: e2 };
      });
    } catch (e3) {
      var e4 = '全双工实时语音启动失败：' + errMsg(e3);
      emit(opts, 'duplex_failed', { error: e4 });
      return Promise.resolve({ ok: false, error: e4 });
    }
  }

  function stopDuplex(opts) {
    opts = opts || {};
    var DV = getDuplex();
    if (!DV || typeof DV.stop !== 'function') {
      return Promise.resolve({ ok: false, error: '未配置豆包语音/全双工不可用（XZDuplexVoice 未加载）' });
    }
    try {
      var r = DV.stop();
      if (r && typeof r.then === 'function') {
        return Promise.resolve(r).then(
          function () { emit(opts, 'duplex_stopped'); return { ok: true, error: '' }; },
          function (e) { return { ok: false, error: '结束全双工实时语音失败：' + errMsg(e) }; }
        );
      }
      emit(opts, 'duplex_stopped');
      return Promise.resolve({ ok: true, error: '' });
    } catch (e2) {
      return Promise.resolve({ ok: false, error: '结束全双工实时语音失败：' + errMsg(e2) });
    }
  }

  /* ---------- 录音（AudioContext 采集，仅在用户点击时开启） ---------- */
  var recorder = null;

  function _cleanupRec(rec) {
    if (!rec) return;
    try { if (rec.node) { rec.node.onaudioprocess = null; rec.node.disconnect(); } } catch (e0) {}
    try { if (rec.src) rec.src.disconnect(); } catch (e1) {}
    try {
      if (rec.stream && typeof rec.stream.getTracks === 'function') {
        var tracks = rec.stream.getTracks();
        for (var i = 0; i < tracks.length; i++) { try { tracks[i].stop(); } catch (e) {} }
      }
    } catch (e2) {}
    try { if (rec.ctx && typeof rec.ctx.close === 'function') rec.ctx.close(); } catch (e3) {}
  }

  function startRaiseMic(opts) {
    opts = opts || {};
    if (recorder) return Promise.resolve({ ok: true, already: true, error: '' });
    var nav = getNav();
    if (!nav || !nav.mediaDevices || typeof nav.mediaDevices.getUserMedia !== 'function') {
      return Promise.resolve({ ok: false, already: false, error: '当前环境不支持麦克风录音（navigator.mediaDevices 不可用）；请改用文字提问' });
    }
    var AC = G.AudioContext || G.webkitAudioContext || (typeof AudioContext !== 'undefined' ? AudioContext : null);
    if (!AC) {
      return Promise.resolve({ ok: false, already: false, error: '当前环境不支持音频采集（AudioContext 不可用）；请改用文字提问' });
    }
    emit(opts, 'mic');
    var gp;
    try {
      gp = nav.mediaDevices.getUserMedia({
        audio: { channelCount: 1, echoCancellation: true, noiseSuppression: true, autoGainControl: true }
      });
    } catch (eA) {
      return Promise.resolve({ ok: false, already: false, error: '无法开启麦克风：' + errMsg(eA) });
    }
    return Promise.resolve(gp).then(function (stream) {
      if (recorder) {
        try { stream.getTracks().forEach(function (t) { t.stop(); }); } catch (e0) {}
        return { ok: true, already: true, error: '' };
      }
      var ctx = new AC();
      var src = ctx.createMediaStreamSource(stream);
      var node = ctx.createScriptProcessor(4096, 1, 1);
      var rec = {
        stream: stream, ctx: ctx, src: src, node: node,
        sr: ctx.sampleRate || 48000,
        chunks: [], hasSpeech: false, lastLoud: 0, startedAt: nowMs()
      };
      node.onaudioprocess = function (ev) {
        if (recorder !== rec) return;
        try {
          var d = ev.inputBuffer.getChannelData(0);
          var cp = new Float32Array(d.length);
          cp.set(d);
          rec.chunks.push(cp);
          var sum = 0, k;
          for (k = 0; k < d.length; k++) sum += d[k] * d[k];
          var rms = Math.sqrt(sum / Math.max(1, d.length));
          if (rms > 0.010) { rec.hasSpeech = true; rec.lastLoud = nowMs(); }
        } catch (e1) {}
      };
      try { src.connect(node); node.connect(ctx.destination); } catch (e2) {}
      if (ctx.state === 'suspended' && typeof ctx.resume === 'function') {
        try { var pr = ctx.resume(); if (pr && typeof pr.catch === 'function') pr.catch(function () {}); } catch (e3) {}
      }
      recorder = rec;
      return { ok: true, already: false, error: '' };
    }).catch(function (e) {
      return { ok: false, already: false, error: '无法开启麦克风：' + errMsg(e) };
    });
  }

  /* 放弃当前录音（停止并释放麦克风，不调用 ASR） */
  function cancelRaiseMic() {
    var rec = recorder;
    if (!rec) return false;
    recorder = null;
    _cleanupRec(rec);
    return true;
  }

  /* 停止录音 → WAV16k base64 → ASR → /ask/case → 全双工说出回答；ASR 失败/空文本不提交问答 */
  function stopAndAsk(opts) {
    opts = opts || {};
    var rec = recorder;
    if (!rec) {
      return Promise.resolve({
        ok: false, stage: 'record', tool: 'case_qa', code: 'NOT_RECORDING',
        message: '当前没有正在进行的录音：请先点击“语音提问”开始录音'
      });
    }
    recorder = null;
    _cleanupRec(rec);
    var total = 0, j;
    for (j = 0; j < rec.chunks.length; j++) total += rec.chunks[j].length;
    if (!total || total < 1600) {
      return Promise.resolve({
        ok: false, stage: 'record', tool: 'case_qa', code: 'TOO_SHORT',
        message: '录音过短或未检测到有效语音，未发送语音识别；请重新点击“语音提问”说话'
      });
    }
    var merged = new Float32Array(total), off = 0;
    for (j = 0; j < rec.chunks.length; j++) { merged.set(rec.chunks[j], off); off += rec.chunks[j].length; }
    var pcm16 = resample16k(merged, rec.sr);
    var b64;
    try { b64 = b64Buf(encodeWav(pcm16)); }
    catch (e0) {
      return Promise.resolve({
        ok: false, stage: 'encoding', tool: 'case_qa', code: 'ENCODE_FAILED',
        message: '音频编码失败：' + errMsg(e0)
      });
    }
    emit(opts, 'asr');
    return callAsr(b64).then(function (r) {
      if (!r || !r.ok) {
        return {
          ok: false, stage: 'asr', tool: 'case_qa', code: 'ASR_FAILED',
          message: '语音识别失败：' + ((r && r.message) ? r.message : '未知错误')
        };
      }
      var txt = trim(r.text);
      if (!txt) {
        return {
          ok: false, stage: 'asr', tool: 'case_qa', code: 'ASR_EMPTY',
          message: '语音识别返回空文本（可能未检测到清晰语音），未提交问答'
        };
      }
      return askFlow(txt, opts).then(function (d) {
        d.asr_text = txt;
        if (d.ok) d.stage = d.spoken ? 'spoken' : 'done';
        else if (!d.stage) d.stage = 'ask';
        return d;
      });
    });
  }

  /* ================= 面板 ================= */
  function injectStyle() {
    if (injected) return;
    if (typeof document === 'undefined') { injected = true; return; }
    if (document.getElementById(STYLE_ID)) { injected = true; return; }
    var s = document.createElement('style');
    s.id = STYLE_ID;
    s.textContent = [
      '.va-root{margin:6px 0 4px;border:1px solid rgba(139,92,246,.35);border-radius:14px;background:linear-gradient(180deg,rgba(255,255,255,.98),rgba(248,247,255,.97));padding:12px 14px;display:flex;flex-direction:column;gap:9px;color:#1b2436;font-size:12px;line-height:1.55;box-sizing:border-box}',
      '.va-root *{box-sizing:border-box}',
      '.va-head{display:flex;align-items:center;gap:8px;flex-wrap:wrap}',
      '.va-title{font-size:14px;font-weight:700}',
      '.va-sub{font-size:10.5px;color:#7a879f}',
      '.va-meta{display:flex;gap:6px;flex-wrap:wrap}',
      '.va-meta-item{font-size:10.5px;padding:1px 7px;border-radius:7px;background:rgba(139,92,246,.08);border:1px solid rgba(139,92,246,.25);color:#4a5670;white-space:nowrap}',
      '.va-meta-item.ok{background:rgba(74,222,128,.14);border-color:rgba(74,222,128,.4);color:#1e7d4f}',
      '.va-meta-item.err{background:rgba(255,93,162,.1);border-color:rgba(255,93,162,.4);color:#a32857}',
      '.va-btns{display:flex;gap:6px;flex-wrap:wrap}',
      '.va-btn{height:30px;font-size:11.5px;padding:0 11px;border-radius:8px;border:1px solid rgba(23,38,74,.12);background:#fff;color:#1b2436;cursor:pointer;font-family:inherit;white-space:nowrap}',
      '.va-btn:hover{border-color:rgba(139,92,246,.6);color:#5b21b6;background:rgba(139,92,246,.06)}',
      '.va-btn:disabled{opacity:.55;cursor:not-allowed}',
      '.va-btn.primary{background:linear-gradient(120deg,#7c3aed,#8b5cf6);border-color:transparent;color:#fff;font-weight:700}',
      '.va-btn.rec{background:linear-gradient(120deg,#dc2626,#ef4444);border-color:transparent;color:#fff;font-weight:700}',
      '.va-btn.on{background:rgba(139,92,246,.16);border-color:rgba(139,92,246,.6);color:#5b21b6;font-weight:700}',
      '.va-question{font-size:11.5px;color:#1b2436;background:rgba(139,92,246,.06);border:1px solid rgba(139,92,246,.2);border-radius:8px;padding:5px 8px;word-break:break-word;white-space:pre-wrap}',
      '.va-q-label{font-size:10.5px;font-weight:700;color:#5b21b6;margin-right:5px}',
      '.va-ans-label{font-size:10.5px;font-weight:700;color:#44506a}',
      '.va-loading{font-size:11px;color:#5b21b6;display:none}',
      '.va-loading.show{display:block}',
      '.va-answer{font-size:15px;line-height:1.65;white-space:pre-wrap;word-break:break-word;background:#fff;border:1px solid rgba(23,38,74,.1);border-left:4px solid #8b5cf6;border-radius:11px;padding:10px 12px;max-height:240px;overflow-y:auto}',
      '.va-answer.empty{font-size:11.5px;color:#8b96ab;border-left-color:rgba(139,92,246,.3)}',
      '.va-warn{font-size:11px;font-weight:700;color:#8a6415;background:rgba(255,196,102,.18);border:1px solid rgba(255,196,102,.5);border-radius:8px;padding:4px 8px;display:none}',
      '.va-warn.show{display:block}',
      '.va-speak{font-size:10.5px;color:#4a5670;white-space:pre-wrap}',
      '.va-speak.ok{color:#1e7d4f}',
      '.va-speak.err{color:#a32857;font-weight:700}',
      '.va-cits{display:flex;flex-direction:column;gap:5px}',
      '.va-cits-h{font-size:10.5px;font-weight:700;color:#44506a}',
      '.va-cits-empty{font-size:10.5px;color:#8b96ab}',
      '.va-cit{border:1px solid rgba(23,38,74,.08);border-left:3px solid #8b5cf6;border-radius:8px;background:#fbfaff;padding:6px 8px;display:flex;flex-direction:column;gap:3px}',
      '.va-cit-top{display:flex;align-items:center;gap:5px;flex-wrap:wrap}',
      '.va-cit-title{font-size:11.5px;font-weight:700;word-break:break-word}',
      '.va-badge{font-size:9.5px;font-weight:700;padding:1px 7px;border-radius:7px;border:1px solid rgba(23,38,74,.12);background:rgba(23,38,74,.05);color:#44506a;white-space:nowrap}',
      '.va-badge.info{background:rgba(99,102,241,.12);border-color:rgba(99,102,241,.4);color:#4338ca}',
      '.va-badge.ok{background:rgba(74,222,128,.14);border-color:rgba(74,222,128,.4);color:#1e7d4f}',
      '.va-badge.warn{background:rgba(255,196,102,.2);border-color:rgba(255,196,102,.5);color:#8a6415}',
      '.va-badge.err{background:rgba(255,93,162,.14);border-color:rgba(255,93,162,.4);color:#a32857}',
      '.va-badge.muted{background:rgba(148,163,184,.18);border-color:rgba(148,163,184,.4);color:#4b5563}',
      '.va-cit-ref{font-family:Consolas,Menlo,monospace;font-size:9.5px;padding:1px 5px;border-radius:5px;background:rgba(23,38,74,.05);color:#44506a;word-break:break-all}',
      '.va-cit-snip{font-size:10.5px;color:#51607a;word-break:break-word}',
      '.va-cit-quote{font-size:10.5px;color:#5b21b6;background:rgba(139,92,246,.07);border-radius:6px;padding:2px 6px;word-break:break-word}',
      '.va-fups{display:flex;gap:5px;flex-wrap:wrap}',
      '.va-fubtn{font-size:10.5px;padding:2px 8px;border-radius:9px;border:1px solid rgba(139,92,246,.35);background:#fff;color:#5b21b6;cursor:pointer;font-family:inherit;text-align:left}',
      '.va-fubtn:hover{background:rgba(139,92,246,.08)}',
      '.va-fubtn:disabled{opacity:.55;cursor:not-allowed}',
      '.va-subline{font-size:10.5px;color:#4a5670;white-space:pre-wrap;word-break:break-word;background:rgba(23,38,74,.03);border:1px dashed rgba(23,38,74,.14);border-radius:8px;padding:4px 8px}',
      '.va-subline.ok{color:#0f5f57;border-color:rgba(20,184,166,.4);background:rgba(20,184,166,.05)}',
      '.va-subline.err{color:#a32857;border-color:rgba(255,93,162,.4);background:rgba(255,93,162,.06)}',
      '.va-error{font-size:11px;color:#a32857;background:rgba(255,93,162,.08);border:1px solid rgba(255,93,162,.35);border-radius:8px;padding:4px 8px;white-space:pre-wrap;word-break:break-word;display:none}',
      '.va-error.show{display:block}',
      '.va-composer{display:flex;gap:6px;flex-wrap:wrap;align-items:center}',
      '.va-input{flex:1 1 240px;min-width:160px;height:32px;border:1px solid rgba(23,38,74,.16);border-radius:9px;background:#fff;color:#1b2436;font-family:inherit;font-size:12px;padding:0 9px;outline:none}',
      '.va-input:focus{border-color:rgba(139,92,246,.7);box-shadow:0 0 0 2px rgba(139,92,246,.12)}',
      '.va-status{font-size:10.5px;color:#4a5670;white-space:pre-wrap}',
      '.va-status.err{color:#a32857}',
      '.va-status.ok{color:#1e7d4f}',
      '.va-hint{font-size:10px;color:#8a6415;background:rgba(255,196,102,.14);border:1px solid rgba(255,196,102,.4);border-radius:8px;padding:4px 8px}',
      '.va-hist-wrap{display:flex;flex-direction:column;gap:4px}',
      '.va-hist-h{font-size:10.5px;font-weight:700;color:#44506a}',
      '.va-hist-item{border:1px solid rgba(23,38,74,.08);border-radius:8px;background:#fff;padding:4px 8px;cursor:pointer;display:flex;flex-direction:column;gap:1px}',
      '.va-hist-item:hover{border-color:rgba(139,92,246,.5)}',
      '.va-hist-q{font-size:10.5px;font-weight:700;color:#1b2436;word-break:break-word}',
      '.va-hist-a{font-size:10.5px;color:#51607a;word-break:break-word}',
      '.va-hist-empty{font-size:10.5px;color:#8b96ab}',
      '@media(max-width:760px){.va-root{padding:10px}.va-answer{max-height:200px;font-size:14px}.va-btn{height:28px;font-size:11px;padding:0 9px}}'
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

  function setStatus(st, text, kind) {
    if (!st || !st.els || !st.els.status) return;
    st.els.status.textContent = text || '';
    st.els.status.className = 'va-status' + (kind === 'ok' ? ' ok' : (kind === 'err' ? ' err' : ''));
  }
  function setError(st, text) {
    if (!st || !st.els || !st.els.error) return;
    st.els.error.textContent = text || '';
    st.els.error.className = 'va-error' + (text ? ' show' : '');
  }
  function clearError(st) { setError(st, ''); }
  function setLoading(st, text) {
    if (!st || !st.els || !st.els.loading) return;
    st.els.loading.textContent = text || '';
    st.els.loading.className = 'va-loading' + (text ? ' show' : '');
  }
  function setAnswerText(st, text, isEmpty) {
    if (!st || !st.els || !st.els.answer) return;
    st.els.answer.textContent = text || '';
    st.els.answer.className = 'va-answer' + (isEmpty ? ' empty' : '');
  }
  function setBusy(st, b) {
    st.busy = !!b;
    if (st.els.btnSend) st.els.btnSend.disabled = !!b;
    if (st.els.btnMic) st.els.btnMic.disabled = !!b;
    if (st.els.btnClear) st.els.btnClear.disabled = !!b;
    if (st.els.btnText) st.els.btnText.disabled = !!b;
    if (st.els.fups) {
      for (var i = 0; i < st.els.fups.children.length; i++) {
        try { st.els.fups.children[i].disabled = !!b; } catch (e) {}
      }
    }
  }

  function renderCitations(st, cits) {
    var box = st.els.cits;
    if (!box) return;
    clear(box);
    box.appendChild(el('div', 'va-cits-h', '可核对引用（' + cits.length + ' 条，ref_id 均来自本案真实数据）'));
    if (!cits.length) {
      box.appendChild(el('div', 'va-cits-empty', '本次回答无库内引用条目。'));
      return;
    }
    for (var i = 0; i < cits.length; i++) {
      (function (c) {
        var card = el('div', 'va-cit');
        var top = el('div', 'va-cit-top');
        top.appendChild(el('span', 'va-badge ' + typeCls(c.type), typeLabel(c.type)));
        top.appendChild(el('span', 'va-cit-title', c.title));
        card.appendChild(top);
        card.appendChild(el('div', 'va-cit-ref', c.ref_id));
        if (c.snippet) card.appendChild(el('div', 'va-cit-snip', c.snippet));
        if (c.quote) card.appendChild(el('div', 'va-cit-quote', '相关句：' + c.quote));
        box.appendChild(card);
      })(cits[i]);
    }
  }

  function renderFollowups(st, followups) {
    var box = st.els.fups;
    if (!box) return;
    clear(box);
    for (var i = 0; i < followups.length; i++) {
      (function (q) {
        var btn = el('button', 'va-fubtn', '追问：' + q);
        btn.type = 'button';
        btn.onclick = function () {
          if (st.busy) return;
          st.els.input.value = q;
          if (st.els.input.focus) { try { st.els.input.focus(); } catch (e) {} }
          setStatus(st, '已把追问填入输入框，可编辑后点击“发送”。', '');
        };
        box.appendChild(btn);
      })(followups[i]);
    }
  }

  function renderHistory(st) {
    var box = st.els.hist;
    if (!box) return;
    clear(box);
    if (!st.history.length) {
      box.appendChild(el('div', 'va-hist-empty', '（暂无历史）'));
      return;
    }
    for (var i = 0; i < st.history.length; i++) {
      (function (t) {
        var item = el('div', 'va-hist-item');
        item.appendChild(el('div', 'va-hist-q', '问：' + clip(t.q, 60)));
        item.appendChild(el('div', 'va-hist-a', '答：' + clip(t.a, 90)));
        item.onclick = function () {
          if (st.busy) return;
          st.els.input.value = t.q;
          if (st.els.input.focus) { try { st.els.input.focus(); } catch (e) {} }
        };
        box.appendChild(item);
      })(st.history[i]);
    }
  }

  function resetPanelView(st) {
    if (!st || !st.els) return;
    st.els.qtext.textContent = '（尚未提问）';
    setAnswerText(st, ANSWER_EMPTY, true);
    st.els.warn.textContent = '';
    st.els.warn.className = 'va-warn';
    st.els.speak.textContent = '';
    st.els.speak.className = 'va-speak';
    setLoading(st, '');
    clearError(st);
    renderCitations(st, []);
    if (st.els.fups) clear(st.els.fups);
    st.els.input.value = '';
    renderHistory(st);
  }

  function resetMicBtn(st) {
    if (!st || !st.els) return;
    st.els.btnMic.textContent = '语音提问';
    st.els.btnMic.className = 'va-btn primary va-btn-mic';
  }

  function refreshRuntime(st) {
    if (!st || st.disposed || !st.els) return;
    var cid = st.caseId ? String(st.caseId) : '';
    if (st.els.metaCase) {
      st.els.metaCase.textContent = cid ? ('案件：' + cid) : '案件：未绑定';
      st.els.metaCase.className = 'va-meta-item' + (cid ? ' ok' : ' err');
    }
    var avail = duplexAvailable();
    var active = isDuplexActive();
    if (st.els.metaDuplex) {
      st.els.metaDuplex.textContent = avail
        ? ('全双工实时语音：可用 · 状态：' + (active ? '活跃' : '待命'))
        : '全双工实时语音：不可用（XZDuplexVoice 未加载）';
      st.els.metaDuplex.className = 'va-meta-item' + (avail ? (active ? ' ok' : '') : ' err');
    }
    if (st.els.btnDuplex) {
      st.els.btnDuplex.textContent = active ? '结束实时语音对话' : '开始实时语音对话';
      st.els.btnDuplex.className = 'va-btn va-btn-duplex' + (active ? ' on' : '');
    }
    if (st.els.metaAsr) {
      st.els.metaAsr.textContent = getBridge()
        ? 'ASR：桥接 asr 优先，失败回退 /voice/asr'
        : 'ASR：HTTP /voice/asr（桌面桥不可用）';
    }
    if (st.els.sub) {
      if (!active) {
        st.els.sub.textContent = '实时字幕：未开启实时语音对话（开启后自动读取 voice.js 实时文本缓冲）。';
        st.els.sub.className = 'va-subline';
      } else {
        var b = readVoiceBufs();
        if (!b.ok) {
          st.els.sub.textContent = '字幕不可用：无法读取 voice.js 的实时文本状态（未修改 voice.js）。';
          st.els.sub.className = 'va-subline err';
        } else {
          st.els.sub.textContent = '实时字幕 ｜ 你说：' + (b.user || '…') + ' ｜ 犀照：' + (b.asst || '…');
          st.els.sub.className = 'va-subline ok';
        }
      }
    }
    if (!st.recording) resetMicBtn(st);
  }

  function startPanelPoll(st) {
    if (st.pollTimer) return;
    if (typeof setInterval !== 'function') return;
    st.pollTimer = setInterval(function () { refreshRuntime(st); }, 500);
    if (st.pollTimer && typeof st.pollTimer.unref === 'function') st.pollTimer.unref();
  }

  function attachCaseDetail(box, caseId) {
    if (!box || typeof box.appendChild !== 'function') return null;
    injectStyle();
    var cid = caseId == null ? '' : String(caseId);
    lastCaseId = cid;

    var existing = (typeof box.querySelector === 'function') ? box.querySelector('.va-root') : null;
    if (existing && existing.__xzVA) {
      var old = existing.__xzVA;
      if (String(old.caseId) !== cid) {
        old.caseId = cid;
        old.history = [];
        old.question = '';
        try { existing.setAttribute('data-case', cid); } catch (e0) {}
        if (old.recording) { cancelRaiseMic(); old.recording = false; }
        resetPanelView(old);
        setStatus(old, '已切换到案件 ' + (cid || '（未绑定）') + '，请重新提问。', '');
      }
      refreshRuntime(old);
      return existing;
    }

    var root = el('div', 'va-root');
    root.setAttribute('data-case', cid);
    var st = {
      caseId: cid, root: root, disposed: false, busy: false, recording: false,
      textOnly: false, question: '', history: [], input: null, els: {}, pollTimer: null
    };

    /* 标题 */
    var head = el('div', 'va-head');
    head.appendChild(el('b', 'va-title', '语音查案 · 全双工实时语音'));
    head.appendChild(el('span', 'va-sub', '说话提问 → 识别文本 → 案件全知问答 /ask/case → 豆包 Seeduplex 全双工实时语音说出回答（不使用语音合成）'));
    root.appendChild(head);

    /* 状态行：案件 / 全双工可用性 / ASR */
    var meta = el('div', 'va-meta');
    var metaCase = el('span', 'va-meta-item', '案件：' + (cid || '未绑定'));
    var metaDuplex = el('span', 'va-meta-item', '全双工实时语音：检查中…');
    var metaAsr = el('span', 'va-meta-item', 'ASR：待命');
    meta.appendChild(metaCase);
    meta.appendChild(metaDuplex);
    meta.appendChild(metaAsr);
    root.appendChild(meta);
    st.els.metaCase = metaCase;
    st.els.metaDuplex = metaDuplex;
    st.els.metaAsr = metaAsr;

    /* 按钮组 */
    var btns = el('div', 'va-btns');
    var btnMic = el('button', 'va-btn primary va-btn-mic', '语音提问');
    btnMic.type = 'button';
    var btnStop = el('button', 'va-btn va-btn-stop', '停止');
    btnStop.type = 'button';
    var btnDuplex = el('button', 'va-btn va-btn-duplex', '开始实时语音对话');
    btnDuplex.type = 'button';
    var btnTextOnly = el('button', 'va-btn va-btn-text', '仅文字回答：关');
    btnTextOnly.type = 'button';
    btnTextOnly.setAttribute('aria-pressed', 'false');
    var btnClear = el('button', 'va-btn va-btn-clear', '清空');
    btnClear.type = 'button';
    btns.appendChild(btnMic);
    btns.appendChild(btnStop);
    btns.appendChild(btnDuplex);
    btns.appendChild(btnTextOnly);
    btns.appendChild(btnClear);
    root.appendChild(btns);
    st.els.btnMic = btnMic;
    st.els.btnStop = btnStop;
    st.els.btnDuplex = btnDuplex;
    st.els.btnTextOnly = btnTextOnly;
    st.els.btnClear = btnClear;
    /* 兼容别名：btnText 供 setBusy 统一禁用 */
    st.els.btnText = btnTextOnly;

    /* 问题区 */
    var qbox = el('div', 'va-question');
    qbox.appendChild(el('span', 'va-q-label', '问题：'));
    var qtext = el('span', 'va-q-text', '（尚未提问）');
    qbox.appendChild(qtext);
    root.appendChild(qbox);
    st.els.qtext = qtext;

    /* 回答区 */
    root.appendChild(el('div', 'va-ans-label', '回答（大字显示 · 可滚动）'));
    var loading = el('div', 'va-loading', '');
    root.appendChild(loading);
    st.els.loading = loading;
    var answer = el('div', 'va-answer empty', ANSWER_EMPTY);
    root.appendChild(answer);
    st.els.answer = answer;
    var warn = el('div', 'va-warn', '');
    root.appendChild(warn);
    st.els.warn = warn;
    var speak = el('div', 'va-speak', '');
    root.appendChild(speak);
    st.els.speak = speak;
    var cits = el('div', 'va-cits');
    root.appendChild(cits);
    st.els.cits = cits;
    var fups = el('div', 'va-fups');
    root.appendChild(fups);
    st.els.fups = fups;

    /* 实时字幕行 */
    var sub = el('div', 'va-subline', '');
    root.appendChild(sub);
    st.els.sub = sub;

    /* 错误区 */
    var error = el('div', 'va-error', '');
    root.appendChild(error);
    st.els.error = error;

    /* 文本提问备选 */
    var row = el('div', 'va-composer');
    var input = document.createElement('input');
    input.type = 'text';
    input.className = 'va-input';
    input.placeholder = '输入问题，回车发送（同样调用 /ask/case，可全双工读出回答）';
    var btnSend = el('button', 'va-btn primary va-btn-send', '发送');
    btnSend.type = 'button';
    row.appendChild(input);
    row.appendChild(btnSend);
    root.appendChild(row);
    st.els.input = input;
    st.els.btnSend = btnSend;
    st.input = input;

    /* 操作状态行 */
    var status = el('div', 'va-status', '');
    root.appendChild(status);
    st.els.status = status;

    root.appendChild(el('div', 'va-hint', '固定提示：回答由大模型基于本案真实数据生成，仅作办案辅助，须办案人员人工复核；不输出有罪推定、法律定性或情绪测谎结论。语音播报走豆包全双工实时语音，不使用语音合成。'));

    /* 对话历史（最近 5 条） */
    var histWrap = el('div', 'va-hist-wrap');
    histWrap.appendChild(el('div', 'va-hist-h', '对话历史（最近 ' + MAX_TURNS + ' 条，点击可回填问题）'));
    var hist = el('div', 'va-hist');
    histWrap.appendChild(hist);
    root.appendChild(histWrap);
    st.els.hist = hist;
    renderHistory(st);
    renderCitations(st, []);

    /* ---------- 面板交互 ---------- */

    function finishRecording() {
      if (st.disposed) return;
      st.recording = false;
      resetMicBtn(st);
      setBusy(st, true);
      clearError(st);
      setLoading(st, '正在停止录音并处理问题…');
      setStatus(st, '正在停止录音并识别语音…', '');
      var histMsgs = historyMessages(st.history);
      var opts = {
        caseId: st.caseId,
        history: histMsgs,
        textOnly: st.textOnly,
        onStage: function (stage) {
          if (st.disposed) return;
          if (stage === 'asr') { setLoading(st, '正在识别语音（ASR）…'); setStatus(st, '正在识别语音…', ''); }
          else if (stage === 'asking') { setLoading(st, '正在查询案件全知问答（/ask/case）…'); setStatus(st, '语音已转写为问题，正在查询案件数据…', ''); }
          else if (stage === 'speaking') { setLoading(st, '正在由豆包 Seeduplex 全双工实时语音说出回答…'); setStatus(st, '正在用全双工实时语音说出回答…', ''); }
        }
      };
      stopAndAsk(opts).then(function (d) {
        if (st.disposed) return;
        setBusy(st, false);
        setLoading(st, '');
        var q = (d && d.asr_text) ? d.asr_text : '';
        if (q) {
          st.question = q;
          st.els.qtext.textContent = q;
          st.els.input.value = q;
        }
        if (d && d.ok) applyAskResult(st, q, d);
        else renderFailure(st, d, !!q);
      }).catch(function (err) {
        if (st.disposed) return;
        setBusy(st, false);
        renderFailure(st, { ok: false, stage: 'ask', code: 'EXCEPTION', message: errMsg(err) }, false);
      });
    }

    btnMic.onclick = function () {
      if (st.busy) return;
      if (st.recording) { finishRecording(); return; }
      if (isDuplexActive()) {
        setError(st, '实时语音对话进行中（麦克风被占用）：请先点击“结束实时语音对话”，再使用语音提问。');
        setStatus(st, '请先结束实时语音对话', 'err');
        return;
      }
      if (!st.caseId) {
        setError(st, '尚未绑定案件：请先 attachCaseDetail(box, caseId)。');
        setStatus(st, '尚未绑定案件', 'err');
        return;
      }
      clearError(st);
      setStatus(st, '正在请求麦克风权限…', '');
      startRaiseMic().then(function (r) {
        if (st.disposed) return;
        if (!r || !r.ok) {
          setError(st, (r && r.error) ? r.error : '无法开启麦克风');
          setStatus(st, '麦克风不可用，未开始录音', 'err');
          return;
        }
        if (r.already && st.recording) return;
        st.recording = true;
        btnMic.textContent = '结束提问并识别';
        btnMic.className = 'va-btn rec va-btn-mic';
        setLoading(st, '');
        setStatus(st, '正在录音：请说出你的问题，说完再次点击“结束提问并识别”。', 'ok');
      });
    };

    function applyAskResult(st2, q, d) {
      st2.question = q || d.question || '';
      st2.els.qtext.textContent = st2.question || '（未记录问题）';
      setAnswerText(st2, d.answer || '（模型未返回回答内容）', !d.answer);
      if (d.insufficient) {
        st2.els.warn.textContent = '数据不足，需人工核实：以下回答未能从本案数据中获得充分依据。';
        st2.els.warn.className = 'va-warn show';
      } else {
        st2.els.warn.textContent = '';
        st2.els.warn.className = 'va-warn';
      }
      renderCitations(st2, d.citations || []);
      renderFollowups(st2, d.followups || []);
      clearError(st2);
      if (st2.textOnly) {
        st2.els.speak.textContent = '仅文字模式：未播报语音（关闭“仅文字回答”后重问即可由全双工实时语音说出）。';
        st2.els.speak.className = 'va-speak';
      } else if (d.spoken) {
        st2.els.speak.textContent = '回答已交由豆包 Seeduplex 全双工实时语音说出（非语音合成）。';
        st2.els.speak.className = 'va-speak ok';
      } else {
        var se = d.speak_error || '全双工实时语音不可用';
        st2.els.speak.textContent = '语音播报未成功：' + se;
        st2.els.speak.className = 'va-speak err';
        setError(st2, '语音播报失败：' + se);
      }
      st2.history = pushTurn(st2.history, { q: st2.question, a: d.answer || '' });
      renderHistory(st2);
      if (!d.spoken && !st2.textOnly) {
        setStatus(st2, '回答已上屏，但语音播报失败（见错误提示）；可稍后重试或切换文字模式。', 'err');
      } else {
        setStatus(st2,
          '回答完成：引用 ' + (d.citations ? d.citations.length : 0) + ' 条' +
          (d.insufficient ? '（数据不足，需人工核实）' : '') +
          (st2.textOnly ? '（仅文字模式，未播报）' : '，已由全双工实时语音播报') +
          '；须人工复核。', 'ok');
      }
    }

    function renderFailure(st2, d, hasQuestion) {
      setLoading(st2, '');
      var msg = (d && d.message) ? d.message : '未知错误';
      var code = (d && d.code) ? d.code : 'ERROR';
      var stage = (d && d.stage) ? d.stage : 'ask';
      if (hasQuestion) st2.els.qtext.textContent = st2.question || '（尚未提问）';
      if (stage === 'asr' || stage === 'record' || stage === 'encoding' || stage === 'input') {
        setError(st2, msg);
        setStatus(st2, '未提交问答：' + msg, 'err');
      } else {
        setError(st2, '问答失败：' + msg + '（' + code + '）');
        setStatus(st2, '问答失败：' + msg, 'err');
      }
      st2.els.speak.textContent = '未播报语音（问答未成功）';
      st2.els.speak.className = 'va-speak err';
    }

    function doAskText(q) {
      setBusy(st, true);
      clearError(st);
      st.question = q;
      st.els.qtext.textContent = q;
      st.els.input.value = '';
      setAnswerText(st, '（正在生成回答…）', true);
      st.els.warn.textContent = '';
      st.els.warn.className = 'va-warn';
      st.els.speak.textContent = '';
      st.els.speak.className = 'va-speak';
      setLoading(st, '正在查询案件全知问答（/ask/case）…');
      setStatus(st, '思考中…', '');
      var histMsgs = historyMessages(st.history);
      askFlow(q, {
        caseId: st.caseId, history: histMsgs, textOnly: st.textOnly,
        onStage: function (stage) {
          if (st.disposed) return;
          if (stage === 'asking') { setLoading(st, '正在查询案件全知问答（/ask/case）…'); setStatus(st, '思考中…', ''); }
          else if (stage === 'speaking') { setLoading(st, '正在由豆包 Seeduplex 全双工实时语音说出回答…'); setStatus(st, '正在用全双工实时语音说出回答…', ''); }
        }
      }).then(function (d) {
        if (st.disposed) return;
        setBusy(st, false);
        setLoading(st, '');
        if (d && d.ok) applyAskResult(st, q, d);
        else renderFailure(st, d, true);
      }).catch(function (err) {
        if (st.disposed) return;
        setBusy(st, false);
        renderFailure(st, { ok: false, stage: 'ask', code: 'EXCEPTION', message: errMsg(err) }, true);
      });
    }

    function sendText() {
      if (st.busy) return;
      var q = trim(st.els.input.value);
      if (!q) {
        setError(st, '请输入问题。');
        setStatus(st, '请输入问题。', 'err');
        return;
      }
      if (!st.caseId) {
        setError(st, '尚未绑定案件：请先 attachCaseDetail(box, caseId)。');
        setStatus(st, '尚未绑定案件', 'err');
        return;
      }
      if (st.recording) { cancelRaiseMic(); st.recording = false; resetMicBtn(st); }
      doAskText(q);
    }

    btnSend.onclick = function () { sendText(); };
    input.onkeydown = function (ev) {
      ev = ev || (typeof event !== 'undefined' ? event : null);
      if (ev && (ev.key === 'Enter' || ev.keyCode === 13)) {
        if (ev.preventDefault) ev.preventDefault();
        sendText();
      }
    };

    btnDuplex.onclick = function () {
      if (st.busy) return;
      if (isDuplexActive()) {
        stopDuplex().then(function (r) {
          if (st.disposed) return;
          if (!r.ok) { setError(st, r.error || '结束全双工实时语音失败'); setStatus(st, '结束实时语音对话失败', 'err'); }
          else { clearError(st); setStatus(st, '已结束全双工实时语音对话，麦克风已释放。', ''); }
          refreshRuntime(st);
        });
        return;
      }
      if (!duplexAvailable()) {
        setError(st, '未配置豆包语音/全双工不可用（XZDuplexVoice 未加载）；请检查 index.html 是否已加载 duplex_voice_bridge.js，并在「设置 → 豆包语音」配置 API Key。');
        setStatus(st, '全双工实时语音不可用', 'err');
        refreshRuntime(st);
        return;
      }
      clearError(st);
      setStatus(st, '正在启动全双工实时语音对话…', '');
      startDuplex().then(function (r) {
        if (st.disposed) return;
        if (!r.ok) {
          setError(st, r.error || '全双工实时语音启动失败');
          setStatus(st, '启动失败：' + (r.error || '未知错误'), 'err');
        } else {
          setStatus(st, '实时语音对话已开启：直接说话即可（字幕来自 voice.js 实时文本缓冲）。', 'ok');
        }
        refreshRuntime(st);
      });
    };

    btnStop.onclick = function () {
      if (st.disposed) return;
      var did = false;
      if (st.recording) {
        cancelRaiseMic();
        st.recording = false;
        resetMicBtn(st);
        did = true;
      }
      if (duplexAvailable() && isDuplexActive()) {
        stopDuplex().then(function (r) {
          if (st.disposed) return;
          if (!r.ok && r.error) setError(st, r.error);
          refreshRuntime(st);
        });
        did = true;
      }
      if (st.busy) { setStatus(st, '已请求停止录音与实时语音（当前问答请求仍会返回结果）。', ''); return; }
      if (did) setStatus(st, '已停止录音与实时语音（麦克风已释放）。', '');
      else setStatus(st, '当前没有正在录音或进行的实时语音对话。', '');
    };

    btnTextOnly.onclick = function () {
      if (st.busy) return;
      st.textOnly = !st.textOnly;
      btnTextOnly.textContent = '仅文字回答：' + (st.textOnly ? '开' : '关');
      btnTextOnly.className = 'va-btn va-btn-text' + (st.textOnly ? ' on' : '');
      try { btnTextOnly.setAttribute('aria-pressed', st.textOnly ? 'true' : 'false'); } catch (e0) {}
      setStatus(st, st.textOnly
        ? '仅文字模式已开启：提问只显示文字回答，不调用全双工语音播报。'
        : '仅文字模式已关闭：回答将由全双工实时语音说出。', '');
    };

    btnClear.onclick = function () {
      if (st.busy) return;
      if (st.recording) { cancelRaiseMic(); st.recording = false; resetMicBtn(st); }
      st.history = [];
      st.question = '';
      resetPanelView(st);
      setStatus(st, '已清空问题、回答、引用与对话历史。', '');
    };

    root.__xzVA = st;
    box.appendChild(root);
    panels.push(st);
    if (typeof xregisterDetailCleanup === 'function') {
      try {
        xregisterDetailCleanup(function () {
          try { if (st.recording) { cancelRaiseMic(); st.recording = false; } } catch (e1) {}
          st.disposed = true;
          if (st.pollTimer) { clearInterval(st.pollTimer); st.pollTimer = null; }
          var idx = panels.indexOf(st);
          if (idx >= 0) panels.splice(idx, 1);
        });
      } catch (e0) {}
    }
    refreshRuntime(st);
    startPanelPoll(st);
    return root;
  }

  var panels = [];

  /* ================= 导出 ================= */
  var api = {
    ask: ask,
    askByVoice: askByVoice,
    startRaiseMic: startRaiseMic,
    cancelRaiseMic: cancelRaiseMic,
    stopAndAsk: stopAndAsk,
    startDuplex: startDuplex,
    stopDuplex: stopDuplex,
    speakAnswer: speakAnswer,
    isDuplexActive: isDuplexActive,
    duplexAvailable: duplexAvailable,
    attachCaseDetail: attachCaseDetail,
    state: function () {
      return { stylesInjected: injected, panels: panels.length, lastCaseId: lastCaseId, recording: !!recorder };
    },
    _core: {
      MAX_TURNS: MAX_TURNS,
      MAX_HISTORY: MAX_HISTORY,
      SPEECH_PARA_MAX: SPEECH_PARA_MAX,
      buildAskPayload: buildAskPayload,
      splitAnswerForSpeech: splitAnswerForSpeech,
      splitLongPiece: splitLongPiece,
      normalizeResult: normalizeResult,
      normalizeCitations: normalizeCitations,
      clipHistory: clipHistory,
      historyMessages: historyMessages,
      pushTurn: pushTurn,
      typeLabel: typeLabel,
      typeCls: typeCls,
      resample16k: resample16k,
      encodeWav: encodeWav,
      b64Buf: b64Buf,
      readVoiceBufs: readVoiceBufs,
      _state: function () { return { recording: !!recorder, lastCaseId: lastCaseId, panels: panels.length }; }
    }
  };
  G.XZVoiceAsk = api;
  if (typeof module !== 'undefined' && module.exports) module.exports = api;
})();
