/* innov_avatar_guide.js - 犀照「现场 3D 数字人实时讲解」前端面板
 * 挂载：案件详情 → window.XZAvatarGuide.attachCaseDetail(box, caseId)（幂等）
 * 讲解稿：POST (window.__xzApiBase || 'http://127.0.0.1:8766') + '/ask/case'
 *         请求 { case_id, question } → { ok:true, answer, citations, insufficient, message? }
 *         仅依据本案真实库内数据由大模型生成 3-6 句简洁讲解稿（失败如实显示后端 message）。
 * 播放：逐句讲解，三种模式
 *   - voice（默认）：window.XZDuplexVoice.speak(sentence)（豆包全双工实时语音，非 TTS；禁止退回 TTS）
 *                    同时若 window.XZAvatar 就绪：setState('speaking') + act(动作名, 句长毫秒)
 *   - sign：window.XZSignAvatar.playText(buildSignText(sentence), { onWord })（3D 数字人手语演示）
 *   - both：语音与手语并发，各自结果独立记录，一方失败不伪造另一方成功
 * 安全：所有后端/用户文本一律 textContent 渲染，不拼接 HTML（防 XSS）；ES5 / IIFE；不自动启动麦克风。
 * 纯逻辑：splitSentences / buildAskPayload / buildSignText / normalizeResponse / normalizeCitations /
 *         normalizeMode / estimateSpeechMs / signFailureText 挂载在 _core，供 Node 测试。
 */
(function () {
  'use strict';
  var G = (typeof window !== 'undefined') ? window : (typeof globalThis !== 'undefined' ? globalThis : {});
  if (G.XZAvatarGuide && G.XZAvatarGuide.attachCaseDetail) return;

  var STYLE_ID = 'xzAvatarGuideStyle';
  var injected = false;
  var DEFAULT_QUESTION = '请用 3-6 句简洁中文，向现场办案人员讲解本案件的关键要点（案情/关键证据/尚需核实事项），只依据本案真实数据，不编造。';
  var MAX_SENTENCES = 6;
  var MAX_SENT_LEN = 80;
  var MAX_SIGN_LEN = 80;
  var MAX_CITATIONS = 12;
  var MODE_LABEL = { voice: '全双工语音', sign: '3D 手语', both: '语音+手语' };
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

  /* ---------- 小工具 ---------- */
  function isArr(v) { return Object.prototype.toString.call(v) === '[object Array]'; }
  function str(v) { return v == null ? '' : String(v); }
  function trim(s) { return str(s).replace(/^\s+|\s+$/g, ''); }
  function clip(s, n) { s = str(s); return s.length > n ? s.slice(0, n) + '…' : s; }
  function errText(e) { return (e && e.message) ? String(e.message) : String(e); }
  function apiBase() { return G.__xzApiBase || 'http://127.0.0.1:8766'; }
  function typeLabel(t) { var k = str(t); return TYPE_LABEL[k] ? TYPE_LABEL[k] : (k || '条目'); }
  function typeCls(t) { var k = str(t); return TYPE_CLS[k] || 'muted'; }

  /* ================================================================== */
  /* 纯逻辑（_core）                                                      */
  /* ================================================================== */

  /* 规范化模型回答文本：去 markdown 装饰、列表符号与行首编号，压缩空白 */
  function normalizeAnswerText(s) {
    s = str(s).replace(/\r\n?/g, '\n');
    s = s.replace(/[*#`>]+/g, '');
    s = s.replace(/^[ \t]*[-•·]\s+/gm, '');
    s = s.replace(/^[ \t]*\d+[\.、\)）]\s*/gm, '');
    s = s.replace(/[ \t]+/g, ' ');
    return s;
  }

  function pushChunk(out, s) {
    s = trim(s);
    if (s) out.push(s);
  }

  /* 超长句再切：优先按中文逗号/顿号/冒号切分，仍超长则按 80 字硬切 */
  function splitLongPiece(piece) {
    var out = [];
    piece = trim(piece);
    if (!piece) return out;
    if (piece.length <= MAX_SENT_LEN) { out.push(piece); return out; }
    var parts = piece.match(/[^，,、：:]+[，,、：:]*/g) || [piece];
    var cur = '';
    var i, p, part;
    for (i = 0; i < parts.length; i++) {
      part = parts[i];
      if (part.length > MAX_SENT_LEN) {
        if (cur) { pushChunk(out, cur); cur = ''; }
        for (p = 0; p < part.length; p += MAX_SENT_LEN) pushChunk(out, part.slice(p, p + MAX_SENT_LEN));
        continue;
      }
      if (cur && cur.length + part.length > MAX_SENT_LEN) { pushChunk(out, cur); cur = ''; }
      cur += part;
    }
    if (cur) pushChunk(out, cur);
    return out;
  }

  /* 分句：按中文句号/分号/问号/叹号/换行切分 → 单句 ≤80 字（过长再切）→ 最多 6 句 */
  function splitSentences(answer) {
    var text = normalizeAnswerText(answer);
    if (!text) return [];
    var pieces = text.match(/[^。；;？！?!\n]+[。；;？！?!\n]*/g) || [];
    var out = [];
    var i, j, piece, subs;
    for (i = 0; i < pieces.length; i++) {
      piece = trim(pieces[i]);
      if (!piece) continue;
      if (!/[^\s。；;？！?!\n]/.test(piece)) continue;
      subs = splitLongPiece(piece);
      for (j = 0; j < subs.length; j++) {
        if (out.length >= MAX_SENTENCES) return out;
        out.push(subs[j]);
      }
    }
    return out;
  }

  /* 构造 /ask/case 请求体：{ case_id, question, limit? }（与 innov_caseqa 保持一致） */
  function buildAskPayload(caseId, opts) {
    opts = opts || {};
    var cid = trim(caseId != null ? caseId : (opts.caseId != null ? opts.caseId : opts.case_id));
    var q = trim(opts.question != null ? opts.question : DEFAULT_QUESTION);
    if (!q) q = DEFAULT_QUESTION;
    var payload = { case_id: cid, question: q };
    var lim = opts.limit != null ? parseInt(opts.limit, 10) : 0;
    if (!isNaN(lim) && lim > 0) payload.limit = lim > MAX_CITATIONS ? MAX_CITATIONS : lim;
    return payload;
  }

  /* 手语演示文本规范化：去 markdown/引号括号，压缩空白，限长 80 */
  function buildSignText(sentence) {
    var s = str(sentence).replace(/\r?\n/g, ' ');
    s = s.replace(/[*#`>_~]/g, '');
    s = s.replace(/[“”"'‘’《》【】\[\]（）()]/g, '');
    s = s.replace(/\s+/g, ' ');
    s = trim(s);
    if (s.length > MAX_SIGN_LEN) s = s.slice(0, MAX_SIGN_LEN);
    return s;
  }

  /* 引用规范化：过滤非法条目、按 ref_id 去重（保持后端真实字段） */
  function normalizeCitations(raw) {
    var arr = isArr(raw) ? raw : [];
    var out = [];
    var seen = {};
    var i, c, ref, ty;
    for (i = 0; i < arr.length; i++) {
      c = arr[i];
      if (!c || typeof c !== 'object') continue;
      ref = trim(c.ref_id);
      if (!ref || seen[ref]) continue;
      seen[ref] = true;
      ty = trim(c.type) || 'item';
      out.push({
        ref_id: ref,
        type: ty,
        title: trim(c.title) || ref,
        snippet: str(c.snippet),
        quote: str(c.quote)
      });
      if (out.length >= MAX_CITATIONS) break;
    }
    return out;
  }

  /* 规范化 /ask/case 响应（缺省补安全默认值，不做任何伪造） */
  function normalizeResponse(d) {
    if (!d || typeof d !== 'object') {
      return { ok: false, error: '后端未返回有效结果。', answer: '', citations: [], insufficient: false, summary: '' };
    }
    if (d.ok === false) {
      return {
        ok: false,
        error: str(d.message || d.error || '案件讲解稿生成失败'),
        answer: '',
        citations: normalizeCitations(d.citations),
        insufficient: d.insufficient === true,
        summary: ''
      };
    }
    var answer = str(d.answer);
    var summary = str(d.summary);
    if (!trim(answer) && trim(summary)) answer = summary;
    return {
      ok: true,
      error: '',
      answer: answer,
      citations: normalizeCitations(d.citations),
      insufficient: d.insufficient === true,
      summary: summary
    };
  }

  /* 模式规范化：仅允许 voice / sign / both（兼容中文标签） */
  function normalizeMode(m) {
    var s = trim(m == null ? '' : m).toLowerCase();
    if (!s) return 'voice';
    if (s === 'voice' || s === 'sign' || s === 'both') return s;
    if (s === '语音' || s === '全双工语音' || s === 'duplex') return 'voice';
    if (s === '手语' || s === '3d手语' || s === 'sign-language') return 'sign';
    if (s === '语音+手语' || s === 'both') return 'both';
    return '';
  }

  /* 估算一句中文语音时长（毫秒）：用于逐句节奏与数字人动作时长，非精确同步 */
  function estimateSpeechMs(sentence) {
    var len = trim(sentence).length;
    var ms = 500 + len * 170;
    if (ms < 1200) ms = 1200;
    if (ms > 12000) ms = 12000;
    return Math.round(ms);
  }

  function signFailureText(sr) {
    if (!sr) return '手语演示失败';
    if (sr.error === 'avatar_not_ready') return sr.message || '数字人尚未就绪（XZAvatar.isReady=false 或缺少受控骨骼接口），无法演示手语';
    if (sr.error === 'no_playable_word') {
      var sk = (isArr(sr.skipped) && sr.skipped.length) ? '（未收录动作词：' + sr.skipped.slice(0, 8).join('、') + '）' : '';
      return '该句没有可用的 3D 手语动作模板' + sk;
    }
    if (sr.error === 'empty_text') return sr.message || '该句没有可演示的文本';
    return sr.message || sr.error || '手语演示失败';
  }

  /* ================================================================== */
  /* 播放状态与事件广播                                                   */
  /* ================================================================== */
  var state = { playing: false, runId: 0, mode: 'voice', index: 0, total: 0, sentence: '', cancel: null };
  var lastScript = null;
  var listeners = [];

  function emitEvent(evt, payload) {
    for (var i = 0; i < listeners.length; i++) {
      try { if (listeners[i] && typeof listeners[i][evt] === 'function') listeners[i][evt](payload); } catch (e) {}
    }
  }
  function notify(evt, payload, cb) {
    emitEvent(evt, payload);
    if (typeof cb === 'function') { try { cb(payload); } catch (e) {} }
  }

  function isPlaying() { return !!state.playing; }

  /* 停止当前讲解：中断循环、结束全双公会话与手语播放（仅在实际播放时调用下游 stop） */
  function doStop() {
    var was = !!state.playing;
    state.runId++;
    state.playing = false;
    state.sentence = '';
    if (was) {
      try { var dv = G.XZDuplexVoice; if (dv && typeof dv.stop === 'function') dv.stop(); } catch (e0) {}
      try { var sa = G.XZSignAvatar; if (sa && typeof sa.stop === 'function') sa.stop(); } catch (e1) {}
      try { var av = G.XZAvatar; if (av && typeof av.setState === 'function') av.setState('idle'); } catch (e2) {}
      var c = state.cancel;
      state.cancel = null;
      if (typeof c === 'function') { try { c(); } catch (e3) {} }
    } else {
      state.cancel = null;
    }
    return { ok: true, stopped: true, wasPlaying: was };
  }

  /* ================================================================== */
  /* 讲解稿生成：POST /ask/case                                            */
  /* ================================================================== */
  function getFetch() {
    if (typeof G.fetch === 'function') return G.fetch;
    if (typeof fetch === 'function') return fetch;
    return null;
  }

  function generateScript(caseId, opts) {
    opts = opts || {};
    return new Promise(function (resolve) {
      var payload = buildAskPayload(caseId, opts);
      if (!payload.case_id) {
        resolve({ ok: false, sentences: [], citations: [], raw: null, error: '尚未绑定案件：请先 attachCaseDetail(box, caseId) 或传入 caseId' });
        return;
      }
      if (!trim(payload.question)) {
        resolve({ ok: false, sentences: [], citations: [], raw: null, error: '讲解稿问题为空。' });
        return;
      }
      var f = (typeof opts.fetchImpl === 'function') ? opts.fetchImpl : getFetch();
      if (!f) {
        resolve({ ok: false, sentences: [], citations: [], raw: null, error: '当前环境不支持网络请求（fetch 不可用）' });
        return;
      }
      var url = String(opts.baseUrl || apiBase()).replace(/\/+$/, '') + '/ask/case';
      var body;
      try { body = JSON.stringify(payload); } catch (e0) {
        resolve({ ok: false, sentences: [], citations: [], raw: null, error: '请求序列化失败：' + errText(e0) });
        return;
      }
      Promise.resolve().then(function () {
        return f(url, { method: 'POST', headers: { 'Content-Type': 'application/json' }, body: body });
      }).then(function (res) {
        if (!res) throw new Error('无响应');
        return res.text().then(function (txt) { return { res: res, txt: txt }; });
      }).then(function (r) {
        var o = null;
        try { o = JSON.parse(r.txt); } catch (e1) { o = null; }
        if (!r.res.ok) {
          var msg = (o && (o.message || o.error)) ? (o.message || o.error) : clip(r.txt, 200);
          resolve({ ok: false, sentences: [], citations: [], raw: o, error: 'HTTP ' + r.res.status + '：' + msg });
          return;
        }
        if (!o || typeof o !== 'object') {
          resolve({ ok: false, sentences: [], citations: [], raw: null, error: '后端返回不是合法 JSON：' + clip(r.txt, 200) });
          return;
        }
        var nr = normalizeResponse(o);
        if (!nr.ok) {
          resolve({ ok: false, sentences: [], citations: nr.citations, raw: o, insufficient: nr.insufficient, error: nr.error });
          return;
        }
        var sentences = splitSentences(nr.answer);
        if (!sentences.length) {
          resolve({ ok: false, sentences: [], citations: nr.citations, raw: o, insufficient: nr.insufficient, error: '模型未返回讲解稿内容（answer/summary 为空）' });
          return;
        }
        lastScript = {
          caseId: payload.case_id,
          sentences: sentences.slice(),
          citations: nr.citations,
          raw: o,
          insufficient: nr.insufficient
        };
        resolve({
          ok: true,
          sentences: sentences,
          citations: nr.citations,
          raw: o,
          insufficient: nr.insufficient,
          caseId: payload.case_id
        });
      }).catch(function (err) {
        resolve({ ok: false, sentences: [], citations: [], raw: null, error: '请求失败：' + errText(err) });
      });
    });
  }

  /* ================================================================== */
  /* 数字人与语音/手语适配                                                 */
  /* ================================================================== */

  /* 语音模式让 3D 数字人配合动作：优先 act(可用动作, 句长毫秒)，失败退回 playGesture('explain')
   * 说明：avatar3d.js 的 XZ_ACT_DEF 无 'explain'，需取 acts() 中的 'point'；失败均忽略，不影响语音。 */
  function animateAvatar(av, ms) {
    if (!av) return false;
    var ready = false;
    try { if (typeof av.isReady === 'function') ready = !!av.isReady(); } catch (e) { ready = false; }
    if (!ready) return false;
    try { if (typeof av.setState === 'function') av.setState('speaking'); } catch (e1) {}
    var action = 'explain';
    try {
      if (typeof av.acts === 'function') {
        var list = av.acts() || [];
        var hasExplain = false, hasPoint = false;
        for (var i = 0; i < list.length; i++) {
          if (list[i] === 'explain') hasExplain = true;
          else if (list[i] === 'point') hasPoint = true;
        }
        if (!hasExplain && hasPoint) action = 'point';
      }
    } catch (e2) {}
    var ok = false;
    try { if (typeof av.act === 'function') ok = av.act(action, ms) !== false; } catch (e3) { ok = false; }
    if (!ok) {
      try { if (typeof av.playGesture === 'function') ok = av.playGesture('explain') !== false; } catch (e4) { ok = false; }
    }
    return ok;
  }

  function safeSpeak(dv, sentence) {
    try {
      var p = dv.speak(sentence);
      return Promise.resolve(p).then(function (r) {
        if (r && r.ok) return { ok: true };
        var err = (r && (r.error || r.message)) ? String(r.error || r.message) : '全双工实时语音播报失败';
        return { ok: false, error: err };
      }, function (e) {
        return { ok: false, error: '全双工实时语音异常：' + errText(e) };
      });
    } catch (e2) {
      return Promise.resolve({ ok: false, error: '全双工实时语音异常：' + errText(e2) });
    }
  }

  function safePlaySign(sa, sentence, onWord) {
    try {
      var txt = buildSignText(sentence);
      if (!txt) return Promise.resolve({ ok: false, error: 'empty_text', message: '该句没有可演示的文本' });
      var p = sa.playText(txt, {
        onWord: function (info) { if (typeof onWord === 'function') { try { onWord(info); } catch (e0) {} } },
        onDone: function () { /* 结果以 Promise 返回值为准，避免重复处理 */ }
      });
      return Promise.resolve(p).then(function (r) {
        if (!r || typeof r !== 'object') return { ok: false, error: 'bad_result', message: '手语演示未返回有效结果' };
        return r;
      }, function (e) {
        return { ok: false, error: 'exception', message: '手语演示异常：' + errText(e) };
      });
    } catch (e2) {
      return Promise.resolve({ ok: false, error: 'exception', message: '手语演示异常：' + errText(e2) });
    }
  }

  /* ================================================================== */
  /* 逐句播放：playScript(opts)                                           */
  /* ================================================================== */
  function playScript(opts) {
    opts = opts || {};
    return new Promise(function (resolve) {
      if (state.playing) { try { doStop(); } catch (e0) {} }
      var mode = normalizeMode(opts.mode);
      if (!mode) {
        resolve({ ok: false, played: [], stopped: false, error: '未知讲解模式：' + str(opts.mode) + '（可选 voice / sign / both）' });
        return;
      }
      var rawList = isArr(opts.sentences) ? opts.sentences : (lastScript && isArr(lastScript.sentences) ? lastScript.sentences : []);
      var sentences = [];
      var i;
      for (i = 0; i < rawList.length; i++) {
        var t = trim(rawList[i]);
        if (t) sentences.push(t);
      }
      if (!sentences.length) {
        resolve({ ok: false, played: [], stopped: false, error: '没有可讲解的句子：请先生成讲解稿或编辑文稿' });
        return;
      }

      var dv = (opts.voice !== undefined) ? opts.voice : G.XZDuplexVoice;
      var sa = (opts.sign !== undefined) ? opts.sign : G.XZSignAvatar;
      var av = (opts.avatar !== undefined) ? opts.avatar : G.XZAvatar;
      var waitFn = (typeof opts.wait === 'function') ? opts.wait : function (ms) { return new Promise(function (r) { setTimeout(r, ms); }); };

      var voiceAvail = !!(dv && typeof dv.speak === 'function');
      var signAvail = !!(sa && typeof sa.playText === 'function');
      var needVoice = (mode === 'voice' || mode === 'both');
      var needSign = (mode === 'sign' || mode === 'both');

      /* 单通道模式缺少依赖：直接如实报错，不伪造、不退回 TTS */
      if (needVoice && !voiceAvail && mode === 'voice') {
        var ev = '全双工语音模块（XZDuplexVoice）未加载或不可用，无法语音讲解（不退回 TTS）';
        notify('onError', { index: 0, total: sentences.length, sentence: '', mode: mode, channel: 'voice', error: ev }, opts.onError);
        resolve({ ok: false, played: [], stopped: false, mode: mode, total: sentences.length, error: ev });
        return;
      }
      if (needSign && !signAvail && mode === 'sign') {
        var es = '3D 手语模块（XZSignAvatar）未加载或不可用，无法手语演示';
        notify('onError', { index: 0, total: sentences.length, sentence: '', mode: mode, channel: 'sign', error: es }, opts.onError);
        resolve({ ok: false, played: [], stopped: false, mode: mode, total: sentences.length, error: es });
        return;
      }
      if (mode === 'both' && !voiceAvail && !signAvail) {
        var eb = '全双工语音（XZDuplexVoice）与 3D 手语（XZSignAvatar）模块均未加载，无法讲解';
        notify('onError', { index: 0, total: sentences.length, sentence: '', mode: mode, channel: 'both', error: eb }, opts.onError);
        resolve({ ok: false, played: [], stopped: false, mode: mode, total: sentences.length, error: eb });
        return;
      }

      var runId = ++state.runId;
      state.playing = true;
      state.mode = mode;
      state.index = 0;
      state.total = sentences.length;
      state.sentence = '';

      var played = [];
      var records = [];
      var errors = [];
      var finished = false;

      function isCancelled() { return runId !== state.runId || !state.playing; }

      function paceOf(sentence) {
        if (opts.paceMs != null && isFinite(+opts.paceMs)) return Math.max(0, Math.round(+opts.paceMs));
        return estimateSpeechMs(sentence);
      }

      function addError(channel, idx, sentence, msg) {
        var full = '第 ' + (idx + 1) + ' 句' + (channel === 'sign' ? '手语' : '全双工语音') + '失败：' + msg;
        errors.push(full);
        notify('onError', { index: idx + 1, total: sentences.length, sentence: sentence, mode: mode, channel: channel, error: msg }, opts.onError);
        return full;
      }

      function finish(stoppedFlag) {
        if (finished) return;
        finished = true;
        state.cancel = null;
        state.playing = false;
        state.sentence = '';
        try { if (av && typeof av.setState === 'function') av.setState('idle'); } catch (e9) {}
        var firstErr = errors.length ? errors[0] : '';
        var res = {
          ok: !stoppedFlag && !firstErr && played.length === sentences.length,
          played: played.slice(),
          records: records.slice(),
          errors: errors.slice(),
          stopped: !!stoppedFlag,
          mode: mode,
          total: sentences.length
        };
        if (firstErr) res.error = firstErr;
        notify('onDone', res, opts.onDone);
        resolve(res);
      }
      state.cancel = function () { finish(true); };

      function next(idx) {
        if (isCancelled()) { finish(true); return; }
        if (idx >= sentences.length) { finish(false); return; }
        var sentence = sentences[idx];
        state.index = idx + 1;
        state.sentence = sentence;
        var info = { index: idx + 1, total: sentences.length, sentence: sentence, mode: mode };
        notify('onSentence', info, opts.onSentence);
        notify('onProgress', info, opts.onProgress);

        var pace = paceOf(sentence);

        /* ---------- voice：全双工实时语音 + 数字人配合动作 ---------- */
        if (mode === 'voice') {
          try { animateAvatar(av, pace); } catch (eA) {}
          safeSpeak(dv, sentence).then(function (vr) {
            if (isCancelled()) { finish(true); return; }
            if (!vr.ok) {
              addError('voice', idx, sentence, vr.error);
              records.push({ index: idx + 1, sentence: sentence, voiceOk: false, signOk: false, error: vr.error });
              finish(false); /* 全双工失败（如未配置 Key）后续句只会重复失败，停止并如实报错 */
              return;
            }
            records.push({ index: idx + 1, sentence: sentence, voiceOk: true, signOk: false });
            played.push(sentence);
            waitFn(pace).then(function () {
              if (isCancelled()) { finish(true); return; }
              next(idx + 1);
            });
          });
          return;
        }

        /* ---------- sign：3D 数字人手语演示 ---------- */
        if (mode === 'sign') {
          safePlaySign(sa, sentence, function (wi) {
            notify('onWord', { index: idx + 1, total: sentences.length, sentence: sentence, word: (wi && wi.word) ? String(wi.word) : '', info: wi }, opts.onWord);
          }).then(function (sr) {
            if (isCancelled()) { finish(true); return; }
            if (sr.ok) {
              records.push({ index: idx + 1, sentence: sentence, voiceOk: false, signOk: true, skipped: isArr(sr.skipped) ? sr.skipped.slice() : [] });
              played.push(sentence);
              next(idx + 1);
              return;
            }
            var smsg = signFailureText(sr);
            addError('sign', idx, sentence, smsg);
            records.push({ index: idx + 1, sentence: sentence, voiceOk: false, signOk: false, error: smsg });
            if (sr.error === 'avatar_not_ready' || sr.error === 'exception') {
              finish(false); /* 数字人未就绪/异常：后续句同样失败，停止并如实报错 */
              return;
            }
            next(idx + 1); /* 该句无可用动作模板：记录失败后继续下一句 */
          });
          return;
        }

        /* ---------- both：语音与手语并发，结果各自独立记录 ---------- */
        if (av && typeof av.isReady === 'function' && typeof av.setState === 'function') {
          try { if (av.isReady()) av.setState('speaking'); } catch (eB0) {}
        }
        var vp = null, sp = null;
        var vErr = '', sErr = '';
        if (voiceAvail) vp = safeSpeak(dv, sentence);
        else vErr = (idx === 0) ? '全双工语音模块（XZDuplexVoice）未加载或不可用' : '全双工语音不可用';
        if (signAvail) {
          sp = safePlaySign(sa, sentence, function (wi) {
            notify('onWord', { index: idx + 1, total: sentences.length, sentence: sentence, word: (wi && wi.word) ? String(wi.word) : '', info: wi }, opts.onWord);
          });
        } else sErr = (idx === 0) ? '3D 手语模块（XZSignAvatar）未加载或不可用' : '手语演示不可用';
        var started = Date.now();
        Promise.all([
          vp || Promise.resolve({ ok: false, error: vErr, skippedCall: true }),
          sp || Promise.resolve({ ok: false, error: sErr, skippedCall: true })
        ]).then(function (arr) {
          var vr = arr[0] || {};
          var sr = arr[1] || {};
          if (isCancelled()) { finish(true); return; }
          var voiceOk = false, signOk = false;
          if (voiceAvail) {
            if (vr.ok) voiceOk = true;
            else {
              vErr = vr.error || '全双工实时语音播报失败';
              voiceAvail = false; /* 后续句不再重复调用语音，避免逐句重复报错 */
              addError('voice', idx, sentence, vErr);
            }
          } else if (idx === 0) {
            addError('voice', idx, sentence, vErr);
          }
          if (signAvail) {
            if (sr.ok) signOk = true;
            else {
              sErr = signFailureText(sr);
              addError('sign', idx, sentence, sErr);
              if (sr.error === 'avatar_not_ready' || sr.error === 'exception') signAvail = false;
            }
          } else if (idx === 0) {
            addError('sign', idx, sentence, sErr);
          }
          records.push({
            index: idx + 1, sentence: sentence,
            voiceOk: voiceOk, signOk: signOk,
            voiceError: voiceOk ? undefined : (vErr || undefined),
            signError: signOk ? undefined : (sErr || undefined)
          });
          if (voiceOk || signOk) played.push(sentence);
          if (!voiceAvail && !signAvail) { finish(false); return; }
          var remain = pace - (Date.now() - started);
          if (remain < 0) remain = 0;
          waitFn(remain).then(function () {
            if (isCancelled()) { finish(true); return; }
            next(idx + 1);
          });
        });
      }

      next(0);
    });
  }

  /* ================================================================== */
  /* 面板样式                                                             */
  /* ================================================================== */
  function injectStyle() {
    if (injected) return;
    if (typeof document === 'undefined') { injected = true; return; }
    if (document.getElementById(STYLE_ID)) { injected = true; return; }
    var s = document.createElement('style');
    s.id = STYLE_ID;
    s.textContent = [
      '.avg-root{margin:6px 0 4px;border:1px solid rgba(20,184,166,.35);border-radius:14px;background:linear-gradient(180deg,rgba(255,255,255,.98),rgba(245,252,251,.97));padding:12px 14px;display:flex;flex-direction:column;gap:9px;color:#1b2436;font-size:12px;line-height:1.55;box-sizing:border-box}',
      '.avg-root *{box-sizing:border-box}',
      '.avg-head{display:flex;align-items:center;gap:8px;flex-wrap:wrap}',
      '.avg-title{font-size:14px;font-weight:700}',
      '.avg-sub{font-size:10.5px;color:#7a879f}',
      '.avg-chips{display:flex;gap:6px;flex-wrap:wrap}',
      '.avg-chip{font-size:10px;font-weight:700;padding:1px 8px;border-radius:7px;border:1px solid rgba(23,38,74,.12);background:rgba(23,38,74,.05);color:#44506a;white-space:nowrap}',
      '.avg-chip.ok{background:rgba(74,222,128,.14);border-color:rgba(74,222,128,.4);color:#1e7d4f}',
      '.avg-chip.warn{background:rgba(255,196,102,.2);border-color:rgba(255,196,102,.5);color:#8a6415}',
      '.avg-chip.err{background:rgba(255,93,162,.14);border-color:rgba(255,93,162,.4);color:#a32857}',
      '.avg-chip.info{background:rgba(99,102,241,.12);border-color:rgba(99,102,241,.4);color:#4338ca}',
      '.avg-chip.muted{background:rgba(148,163,184,.18);border-color:rgba(148,163,184,.4);color:#4b5563}',
      '.avg-row{display:flex;gap:6px;flex-wrap:wrap;align-items:center}',
      '.avg-btn{height:30px;font-size:11.5px;padding:0 11px;border-radius:8px;border:1px solid rgba(23,38,74,.12);background:#fff;color:#1b2436;cursor:pointer;font-family:inherit;white-space:nowrap}',
      '.avg-btn:hover{border-color:rgba(20,184,166,.6);color:#0f766e;background:rgba(20,184,166,.06)}',
      '.avg-btn:disabled{opacity:.55;cursor:not-allowed}',
      '.avg-btn.primary{background:linear-gradient(120deg,#0d9488,#14b8a6);border-color:transparent;color:#fff;font-weight:700}',
      '.avg-btn.danger{border-color:rgba(255,93,162,.5);color:#a32857}',
      '.avg-select{height:30px;font-size:11.5px;padding:0 8px;border-radius:8px;border:1px solid rgba(23,38,74,.16);background:#fff;color:#1b2436;font-family:inherit;outline:none}',
      '.avg-script{width:100%;min-height:72px;max-height:180px;resize:vertical;border:1px solid rgba(23,38,74,.16);border-radius:9px;background:#fff;color:#1b2436;font-family:inherit;font-size:12px;line-height:1.6;padding:7px 9px;outline:none}',
      '.avg-script:focus{border-color:rgba(20,184,166,.7);box-shadow:0 0 0 2px rgba(20,184,166,.12)}',
      '.avg-subtitle{border:1px solid rgba(20,184,166,.3);border-radius:11px;background:linear-gradient(120deg,rgba(13,148,136,.07),rgba(20,184,166,.03));padding:9px 11px;display:flex;flex-direction:column;gap:5px}',
      '.avg-sub-top{display:flex;align-items:center;gap:8px;flex-wrap:wrap;font-size:10.5px;color:#4a5670}',
      '.avg-prog{font-weight:700;color:#0f766e}',
      '.avg-playstate{font-weight:700;color:#4338ca}',
      '.avg-sub-cur{font-size:19px;font-weight:700;line-height:1.45;color:#0f3d38;word-break:break-word;min-height:28px}',
      '.avg-word{font-size:10.5px;color:#7a879f;min-height:14px}',
      '.avg-sub-full{font-size:11px;color:#51607a;display:flex;flex-wrap:wrap;gap:2px 4px;max-height:96px;overflow-y:auto;word-break:break-word}',
      '.avg-full-s{padding:0 3px;border-radius:5px;cursor:pointer}',
      '.avg-full-s:hover{background:rgba(20,184,166,.1)}',
      '.avg-full-s.active{background:rgba(20,184,166,.18);color:#0f5f57;font-weight:700}',
      '.avg-sents{display:flex;flex-direction:column;gap:4px}',
      '.avg-sent{display:flex;align-items:flex-start;gap:6px;border:1px solid rgba(23,38,74,.08);border-left:3px solid rgba(20,184,166,.45);border-radius:8px;background:#fbfefe;padding:5px 7px}',
      '.avg-sent.active{border-left-color:#0d9488;background:rgba(20,184,166,.1);box-shadow:0 0 0 1px rgba(20,184,166,.25)}',
      '.avg-sent-btn{flex:0 0 auto;width:24px;height:24px;border-radius:7px;border:1px solid rgba(20,184,166,.4);background:#fff;color:#0f766e;cursor:pointer;font-size:10px;line-height:1;padding:0}',
      '.avg-sent-btn:hover{background:rgba(20,184,166,.12)}',
      '.avg-sent-btn:disabled{opacity:.5;cursor:not-allowed}',
      '.avg-sent-num{flex:0 0 auto;font-size:10.5px;font-weight:700;color:#7a879f;padding-top:3px}',
      '.avg-sent-text{flex:1 1 auto;font-size:12px;word-break:break-word}',
      '.avg-empty{font-size:11px;color:#8b96ab;padding:4px 2px}',
      '.avg-warn{font-size:11px;font-weight:700;color:#8a6415;background:rgba(255,196,102,.18);border:1px solid rgba(255,196,102,.5);border-radius:8px;padding:4px 8px;word-break:break-word}',
      '.avg-err{font-size:11px;font-weight:700;color:#a32857;background:rgba(255,93,162,.08);border:1px solid rgba(255,93,162,.35);border-radius:8px;padding:4px 8px;white-space:pre-wrap;word-break:break-word}',
      '.avg-status{font-size:10.5px;color:#4a5670;white-space:pre-wrap}',
      '.avg-status.ok{color:#1e7d4f}.avg-status.err{color:#a32857}.avg-status.warn{color:#8a6415}',
      '.avg-cits{display:flex;flex-direction:column;gap:5px}',
      '.avg-cits-h{font-size:10.5px;font-weight:700;color:#44506a}',
      '.avg-cit{border:1px solid rgba(23,38,74,.08);border-left:3px solid #14b8a6;border-radius:8px;background:#fbfefe;padding:6px 8px;display:flex;flex-direction:column;gap:3px}',
      '.avg-cit-top{display:flex;align-items:center;gap:5px;flex-wrap:wrap}',
      '.avg-badge{font-size:9.5px;font-weight:700;padding:1px 7px;border-radius:7px;border:1px solid rgba(23,38,74,.12);background:rgba(23,38,74,.05);color:#44506a;white-space:nowrap}',
      '.avg-badge.info{background:rgba(99,102,241,.12);border-color:rgba(99,102,241,.4);color:#4338ca}',
      '.avg-badge.ok{background:rgba(74,222,128,.14);border-color:rgba(74,222,128,.4);color:#1e7d4f}',
      '.avg-badge.warn{background:rgba(255,196,102,.2);border-color:rgba(255,196,102,.5);color:#8a6415}',
      '.avg-badge.err{background:rgba(255,93,162,.14);border-color:rgba(255,93,162,.4);color:#a32857}',
      '.avg-badge.muted{background:rgba(148,163,184,.18);border-color:rgba(148,163,184,.4);color:#4b5563}',
      '.avg-cit-title{font-size:11.5px;font-weight:700;word-break:break-word}',
      '.avg-cit-ref{font-family:Consolas,Menlo,monospace;font-size:9.5px;padding:1px 5px;border-radius:5px;background:rgba(23,38,74,.05);color:#44506a;word-break:break-all}',
      '.avg-cit-snip{font-size:10.5px;color:#51607a;word-break:break-word}',
      '.avg-cit-quote{font-size:10.5px;color:#0f766e;background:rgba(20,184,166,.06);border-radius:6px;padding:2px 6px;word-break:break-word}',
      '.avg-foot{font-size:10px;color:#8a6415;background:rgba(255,196,102,.14);border:1px solid rgba(255,196,102,.4);border-radius:8px;padding:4px 8px}',
      '@media(max-width:760px){.avg-root{padding:10px}.avg-sub-cur{font-size:16px}.avg-btn,.avg-select{height:32px}.avg-row .avg-btn.primary{flex:1 1 100%}}'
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
  function modeLabel(m) { return MODE_LABEL[m] || str(m); }

  /* ================================================================== */
  /* 面板：attachCaseDetail(box, caseId)（幂等）                           */
  /* ================================================================== */
  function attachCaseDetail(box, caseId) {
    if (!box || typeof box.appendChild !== 'function') return null;
    injectStyle();
    var cid = caseId == null ? '' : String(caseId);

    var existing = (typeof box.querySelector === 'function') ? box.querySelector('.avg-root') : null;
    if (existing && existing.__xzAVG) {
      var old = existing.__xzAVG;
      if (String(old.caseId) !== cid) {
        if (old.playingLocal && isPlaying()) { try { doStop(); } catch (e00) {} }
        old.caseId = cid;
        old.sentences = [];
        old.citations = [];
        try { existing.setAttribute('data-case', cid); } catch (e01) {}
        old.els.txt.value = '';
        old.els.cur.textContent = '已切换到案件 ' + cid + '，请重新生成讲解稿。';
        old.els.word.textContent = '';
        old.els.prog.textContent = '第 0/0 句';
        old.els.state.textContent = '待生成';
        clear(old.els.full);
        clear(old.els.cits);
        old.els.warn.style.display = 'none';
        old.els.err.style.display = 'none';
        old.errLines = [];
        old.sentRows = [];
        old.fullSpans = [];
        old.sentBtns = [];
        old.current = -1;
        clear(old.els.sents);
        old.els.sents.appendChild(el('div', 'avg-empty', '已切换到案件 ' + cid + '，请重新生成讲解稿。'));
        old.setStatus('已切换到案件 ' + cid + '，请重新生成讲解稿。', '');
        old.refreshChips();
        old.syncButtons();
      }
      return existing;
    }

    var root = el('div', 'avg-root');
    root.setAttribute('data-case', cid);

    var st = {
      caseId: cid, root: root, busy: false, disposed: false, playingLocal: false,
      mode: 'voice', sentences: [], citations: [], current: -1, singleCtx: null,
      errLines: [], sentRows: [], fullSpans: [], sentBtns: [], timer: null, listener: null,
      els: {}
    };

    /* ---------- 顶部 ---------- */
    var head = el('div', 'avg-head');
    head.appendChild(el('b', 'avg-title', '现场 3D 数字人讲解（大模型 · 全双工语音 / 手语）'));
    head.appendChild(el('span', 'avg-sub', '讲解稿由大模型基于本案真实数据生成；3D 数字人用豆包全双工实时语音（非 TTS）或 3D 手语逐句讲解'));
    root.appendChild(head);

    /* ---------- 状态行 ---------- */
    var chips = el('div', 'avg-chips');
    var cAvatar = el('span', 'avg-chip info', '数字人：检测中…');
    var cDuplex = el('span', 'avg-chip info', '全双工语音：检测中…');
    var cSign = el('span', 'avg-chip info', '手语：检测中…');
    var cWorld = el('span', 'avg-chip muted', '现场：检测中…');
    chips.appendChild(cAvatar);
    chips.appendChild(cDuplex);
    chips.appendChild(cSign);
    chips.appendChild(cWorld);
    root.appendChild(chips);

    /* ---------- 生成讲解稿 ---------- */
    var genRow = el('div', 'avg-row');
    var btnGen = el('button', 'avg-btn primary', '生成讲解稿（大模型 · 真实案件数据）');
    btnGen.type = 'button';
    genRow.appendChild(btnGen);
    genRow.appendChild(el('span', 'avg-sub', '调用 /ask/case，仅依据本案真实数据，3-6 句，可编辑'));
    root.appendChild(genRow);

    var txt = document.createElement('textarea');
    txt.className = 'avg-script';
    txt.placeholder = '点击上方按钮生成讲解稿，或手动编辑（每行一句，最多 6 句，每句不超过 80 字）';
    txt.setAttribute('spellcheck', 'false');
    root.appendChild(txt);

    /* ---------- 播放控制 ---------- */
    var playRow = el('div', 'avg-row');
    var modeSel = document.createElement('select');
    modeSel.className = 'avg-select';
    var modeOpts = [
      { v: 'voice', t: '模式：全双工语音（豆包实时 · 非 TTS）' },
      { v: 'sign', t: '模式：3D 手语演示' },
      { v: 'both', t: '模式：语音 + 手语' }
    ];
    for (var mo = 0; mo < modeOpts.length; mo++) {
      var op = document.createElement('option');
      op.value = modeOpts[mo].v;
      op.textContent = modeOpts[mo].t;
      modeSel.appendChild(op);
    }
    modeSel.value = 'voice';
    playRow.appendChild(modeSel);
    var btnPlay = el('button', 'avg-btn primary', '开始讲解');
    btnPlay.type = 'button';
    var btnStop = el('button', 'avg-btn danger', '停止');
    btnStop.type = 'button';
    var btnReplay = el('button', 'avg-btn', '重播');
    btnReplay.type = 'button';
    playRow.appendChild(btnPlay);
    playRow.appendChild(btnStop);
    playRow.appendChild(btnReplay);
    root.appendChild(playRow);

    /* ---------- 字幕区 ---------- */
    var subtitle = el('div', 'avg-subtitle');
    var subTop = el('div', 'avg-sub-top');
    var prog = el('span', 'avg-prog', '第 0/0 句');
    var playStateEl = el('span', 'avg-playstate', '待讲解');
    subTop.appendChild(prog);
    subTop.appendChild(playStateEl);
    subtitle.appendChild(subTop);
    var cur = el('div', 'avg-sub-cur', '点击「生成讲解稿」后开始讲解，当前句将大字显示在这里。');
    subtitle.appendChild(cur);
    var wordEl = el('div', 'avg-word', '');
    subtitle.appendChild(wordEl);
    var full = el('div', 'avg-sub-full');
    subtitle.appendChild(full);
    root.appendChild(subtitle);

    /* ---------- 讲解句列表（单句播放） ---------- */
    var sentsWrap = el('div', 'avg-sents');
    root.appendChild(sentsWrap);

    /* ---------- 警告 / 错误 / 状态 ---------- */
    var warnEl = el('div', 'avg-warn', '');
    warnEl.style.display = 'none';
    root.appendChild(warnEl);
    var errEl = el('div', 'avg-err', '');
    errEl.style.display = 'none';
    root.appendChild(errEl);
    var statusEl = el('div', 'avg-status', '');
    root.appendChild(statusEl);

    /* ---------- 引用卡片 ---------- */
    var citsWrap = el('div', 'avg-cits');
    root.appendChild(citsWrap);

    root.appendChild(el('div', 'avg-foot', '固定提示：讲解稿由大模型基于本案真实数据生成，仅作办案辅助，须办案人员人工核对；语音为豆包全双工实时语音（非 TTS），手语为 3D 示意动作（非官方标准动作库）；不输出有罪推定或法律定性。'));

    st.els = {
      root: root, cAvatar: cAvatar, cDuplex: cDuplex, cSign: cSign, cWorld: cWorld,
      btnGen: btnGen, txt: txt, modeSel: modeSel, btnPlay: btnPlay, btnStop: btnStop, btnReplay: btnReplay,
      prog: prog, state: playStateEl, cur: cur, word: wordEl, full: full, sents: sentsWrap,
      warn: warnEl, err: errEl, status: statusEl, cits: citsWrap
    };
    var els = st.els;

    /* ---------- 面板内部辅助 ---------- */
    function setChip(node, text, cls) {
      node.textContent = text;
      node.className = 'avg-chip ' + (cls || 'muted');
    }
    function setStatus(text, cls) {
      els.status.textContent = text;
      els.status.className = 'avg-status' + (cls ? ' ' + cls : '');
    }
    st.setStatus = setStatus;

    function showError(msg) {
      st.errLines.push(msg);
      els.err.textContent = st.errLines.join('\n');
      els.err.style.display = '';
    }
    function clearErrors() {
      st.errLines = [];
      els.err.textContent = '';
      els.err.style.display = 'none';
    }
    function showWarn(msg) {
      els.warn.textContent = msg;
      els.warn.style.display = '';
    }
    function clearWarn() {
      els.warn.textContent = '';
      els.warn.style.display = 'none';
    }

    function syncButtons() {
      var playing = isPlaying();
      var busy = !!st.busy;
      els.btnGen.disabled = busy || playing;
      els.btnPlay.disabled = playing;
      els.btnReplay.disabled = playing;
      els.btnStop.disabled = !playing;
      els.modeSel.disabled = playing;
      for (var k = 0; k < st.sentBtns.length; k++) st.sentBtns[k].disabled = busy;
    }
    st.syncButtons = syncButtons;

    function refreshChips() {
      var av = G.XZAvatar;
      var ready = false;
      try { ready = !!(av && typeof av.isReady === 'function' && av.isReady()); } catch (e0) { ready = false; }
      if (!av) setChip(els.cAvatar, '数字人：未加载（XZAvatar）', 'err');
      else if (ready) setChip(els.cAvatar, '数字人：已就绪', 'ok');
      else setChip(els.cAvatar, '数字人：未就绪（模型加载中）', 'warn');

      var dv = G.XZDuplexVoice;
      if (!dv || typeof dv.speak !== 'function') {
        setChip(els.cDuplex, '全双工语音：未加载（XZDuplexVoice）', 'err');
      } else {
        var act = false;
        try { act = !!(typeof dv.isActive === 'function' && dv.isActive()); } catch (e1) { act = false; }
        if (act) setChip(els.cDuplex, '全双工语音：会话中', 'ok');
        else setChip(els.cDuplex, '全双工语音：就绪（未开启）', 'info');
      }

      var sa = G.XZSignAvatar;
      if (!sa || typeof sa.playText !== 'function') {
        setChip(els.cSign, '手语：未加载（XZSignAvatar）', 'err');
      } else {
        var sp = false;
        try { sp = !!(typeof sa.isPlaying === 'function' && sa.isPlaying()); } catch (e2) { sp = false; }
        if (sp) setChip(els.cSign, '手语：演示中', 'ok');
        else setChip(els.cSign, '手语：就绪', 'info');
      }

      var w = G.XZWorld;
      if (!w || typeof w.getState !== 'function') {
        setChip(els.cWorld, '现场：未加载（XZWorld）', 'muted');
      } else {
        var ws = null;
        try { ws = w.getState(); } catch (e3) { ws = null; }
        if (ws && ws.open) setChip(els.cWorld, '现场：已打开', 'ok');
        else setChip(els.cWorld, '现场：未打开', 'info');
      }
    }
    st.refreshChips = refreshChips;

    function highlight(idx) {
      var i;
      for (i = 0; i < st.sentRows.length; i++) {
        st.sentRows[i].className = 'avg-sent' + (i === idx ? ' active' : '');
      }
      for (i = 0; i < st.fullSpans.length; i++) {
        st.fullSpans[i].className = 'avg-full-s' + (i === idx ? ' active' : '');
      }
    }

    function renderSentList(sentences) {
      clear(els.sents);
      st.sentRows = [];
      st.sentBtns = [];
      if (!sentences.length) {
        els.sents.appendChild(el('div', 'avg-empty', '尚无讲解稿：点击「生成讲解稿」或直接在文本框编辑（每行一句，最多 6 句）。'));
        return;
      }
      for (var i = 0; i < sentences.length; i++) {
        (function (idx, s) {
          var row = el('div', 'avg-sent');
          row.setAttribute('data-idx', String(idx));
          var b = el('button', 'avg-sent-btn', '▶');
          b.type = 'button';
          b.title = '播放这一句';
          b.onclick = function () { playOne(idx); };
          row.appendChild(b);
          row.appendChild(el('span', 'avg-sent-num', (idx + 1) + '.'));
          row.appendChild(el('span', 'avg-sent-text', s));
          els.sents.appendChild(row);
          st.sentRows.push(row);
          st.sentBtns.push(b);
        })(i, sentences[i]);
      }
    }

    function renderFull(sentences) {
      clear(els.full);
      st.fullSpans = [];
      for (var i = 0; i < sentences.length; i++) {
        (function (idx, s) {
          var sp = el('span', 'avg-full-s', s);
          sp.onclick = function () { playOne(idx); };
          els.full.appendChild(sp);
          st.fullSpans.push(sp);
        })(i, sentences[i]);
      }
    }

    function renderCitations(cits) {
      clear(els.cits);
      st.citations = isArr(cits) ? cits.slice() : [];
      if (!st.citations.length) return;
      els.cits.appendChild(el('div', 'avg-cits-h', '可核对引用（' + st.citations.length + ' 条，ref_id 均来自本案真实数据）'));
      for (var i = 0; i < st.citations.length; i++) {
        (function (c) {
          var card = el('div', 'avg-cit');
          var top = el('div', 'avg-cit-top');
          top.appendChild(el('span', 'avg-badge ' + typeCls(c.type), typeLabel(c.type)));
          top.appendChild(el('span', 'avg-cit-title', c.title));
          card.appendChild(top);
          card.appendChild(el('div', 'avg-cit-ref', c.ref_id));
          if (c.snippet) card.appendChild(el('div', 'avg-cit-snip', c.snippet));
          if (c.quote) card.appendChild(el('div', 'avg-cit-quote', '相关句：' + c.quote));
          els.cits.appendChild(card);
        })(st.citations[i]);
      }
    }

    function readSentences() {
      var sents = splitSentences(els.txt.value);
      st.sentences = sents.slice();
      return sents;
    }

    function applyScript(sentences) {
      st.sentences = sentences.slice();
      els.txt.value = sentences.join('\n');
      renderSentList(sentences);
      renderFull(sentences);
      st.current = -1;
      els.cur.textContent = sentences[0] || '';
      els.prog.textContent = '共 ' + sentences.length + ' 句 · 尚未开始';
      els.state.textContent = '待讲解';
      els.word.textContent = '';
    }

    function modeFromSelect() {
      var m = normalizeMode(els.modeSel.value);
      return m || 'voice';
    }

    /* ---------- 按钮：生成讲解稿 ---------- */
    function doGenerate() {
      if (st.busy || isPlaying()) return;
      if (!st.caseId) {
        showError('尚未绑定案件：请先 attachCaseDetail(box, caseId)。');
        setStatus('尚未绑定案件，无法生成讲解稿。', 'err');
        return;
      }
      st.busy = true;
      syncButtons();
      clearErrors();
      clearWarn();
      setStatus('正在调用大模型生成讲解稿（/ask/case，仅依据本案真实数据）…', '');
      els.state.textContent = '生成中…';
      generateScript(st.caseId, { caseId: st.caseId }).then(function (res) {
        st.busy = false;
        if (st.disposed) return;
        syncButtons();
        if (res.citations && res.citations.length) renderCitations(res.citations);
        else renderCitations([]);
        if (res.insufficient) showWarn('数据不足，需人工核实：大模型未能从本案真实数据中获得充分依据，讲解稿仅供参考，请人工核对。');
        if (!res.ok) {
          showError(res.error || '生成讲解稿失败');
          setStatus('生成讲解稿失败：' + (res.error || '未知错误'), 'err');
          els.state.textContent = '生成失败';
          return;
        }
        applyScript(res.sentences);
        setStatus('讲解稿已生成：' + res.sentences.length + ' 句，引用 ' + res.citations.length + ' 条（可编辑后开始讲解）。', 'ok');
        els.state.textContent = '待讲解';
      }).catch(function (err) {
        st.busy = false;
        if (st.disposed) return;
        syncButtons();
        var msg = errText(err);
        showError('生成讲解稿异常：' + msg);
        setStatus('生成讲解稿异常：' + msg, 'err');
      });
    }

    /* ---------- 播放事件（来自模块广播，外部 playScript 也会更新本面板） ---------- */
    function onSentenceEvt(info) {
      if (st.disposed || !info) return;
      var pos = info.index || 0;
      var total = info.total || 0;
      var hiIdx = pos - 1;
      if (st.singleCtx && st.singleCtx.single) {
        pos = st.singleCtx.pos;
        total = st.singleCtx.total;
        hiIdx = st.singleCtx.pos - 1;
      }
      st.current = hiIdx;
      els.prog.textContent = '第 ' + pos + '/' + total + ' 句 · ' + modeLabel(info.mode);
      els.cur.textContent = info.sentence || '';
      els.word.textContent = '';
      els.state.textContent = (st.singleCtx && st.singleCtx.single) ? '单句播放中…' : '正在讲解…';
      highlight(hiIdx);
      syncButtons();
    }
    function onWordEvt(info) {
      if (st.disposed || !info) return;
      els.word.textContent = info.word ? ('手语当前词：' + info.word) : '';
    }
    function onErrorEvt(info) {
      if (st.disposed || !info) return;
      var prefix = info.index ? ('第 ' + info.index + ' 句：') : '';
      showError(prefix + (info.error || '播放失败'));
      refreshChips();
    }
    function onDoneEvt(res) {
      if (st.disposed) return;
      st.playingLocal = false;
      st.singleCtx = null;
      syncButtons();
      refreshChips();
      if (res && res.stopped) {
        els.prog.textContent = '已停止';
        els.state.textContent = '已停止';
        setStatus('讲解已停止。', 'warn');
      } else if (res && res.ok) {
        els.prog.textContent = '讲解完成 · 共 ' + (res.played ? res.played.length : 0) + ' 句';
        els.state.textContent = '已完成';
        setStatus('讲解完成：共 ' + (res.played ? res.played.length : 0) + ' 句。', 'ok');
      } else {
        els.prog.textContent = '讲解结束（有错误）';
        els.state.textContent = '有错误';
        setStatus('讲解结束但出现错误：' + ((res && res.error) || '未知错误'), 'err');
      }
    }
    st.onDoneEvt = onDoneEvt;

    st.listener = {
      onSentence: onSentenceEvt,
      onProgress: onSentenceEvt,
      onWord: onWordEvt,
      onError: onErrorEvt,
      onDone: onDoneEvt
    };
    listeners.push(st.listener);

    /* ---------- 按钮：开始 / 停止 / 重播 / 单句 ---------- */
    function startPlay(singleIdx) {
      if (st.disposed) return;
      if (isPlaying()) { try { doStop(); } catch (e0) {} }
      var mode = modeFromSelect();
      st.mode = mode;
      var sents = readSentences();
      if (!sents.length) {
        showError('还没有讲解稿：请先生成或编辑文稿（每行一句，最多 6 句）。');
        setStatus('还没有讲解稿，无法开始讲解。', 'err');
        return;
      }
      clearErrors();
      st.singleCtx = (singleIdx != null) ? { single: true, pos: singleIdx + 1, total: sents.length } : null;
      var toPlay = (singleIdx != null) ? [sents[singleIdx]] : sents;
      if (!toPlay.length) return;
      st.playingLocal = true;
      st.current = (singleIdx != null) ? singleIdx : -1;
      els.state.textContent = '讲解中…';
      setStatus('正在以「' + modeLabel(mode) + '」讲解（共 ' + toPlay.length + ' 句）…', '');
      syncButtons();
      playScript({ sentences: toPlay, mode: mode }).then(function (res) {
        if (st.disposed) return;
        if (st.playingLocal) onDoneEvt(res); /* 兜底：正常情况下 onDone 已处理 */
      });
    }
    function playOne(i) {
      var sents = readSentences();
      if (!sents[i]) return;
      startPlay(i);
    }
    function doStopClick() {
      if (!isPlaying()) return;
      try { doStop(); } catch (e0) {}
      els.state.textContent = '已停止';
      syncButtons();
      refreshChips();
    }

    btnGen.onclick = doGenerate;
    btnPlay.onclick = function () { startPlay(null); };
    btnReplay.onclick = function () { startPlay(null); };
    btnStop.onclick = doStopClick;
    modeSel.onchange = function () { st.mode = modeFromSelect(); };
    txt.oninput = function () {
      var s = splitSentences(els.txt.value);
      st.sentences = s.slice();
      renderSentList(s);
      renderFull(s);
      if (!isPlaying()) {
        els.prog.textContent = '共 ' + s.length + ' 句（已编辑）· 尚未开始';
        els.state.textContent = s.length ? '待讲解' : '待生成';
      }
    };

    root.__xzAVG = st;
    box.appendChild(root);

    refreshChips();
    syncButtons();
    renderSentList([]);

    if (typeof setInterval === 'function') {
      st.timer = setInterval(function () {
        if (st.disposed) return;
        refreshChips();
        if (!isPlaying() && !st.busy) syncButtons();
      }, 1500);
    }

    var cleanupFn = null;
    try {
      if (typeof xregisterDetailCleanup === 'function') cleanupFn = xregisterDetailCleanup;
      else if (G && typeof G.xregisterDetailCleanup === 'function') cleanupFn = G.xregisterDetailCleanup;
    } catch (eC) { cleanupFn = null; }
    if (typeof cleanupFn === 'function') {
      cleanupFn(function () {
        st.disposed = true;
        try { if (st.timer) clearInterval(st.timer); } catch (e1) {}
        var k = listeners.indexOf(st.listener);
        if (k >= 0) listeners.splice(k, 1);
        if (st.playingLocal && isPlaying()) { try { doStop(); } catch (e2) {} }
      });
    }
    return root;
  }

  /* ================================================================== */
  /* 导出                                                                */
  /* ================================================================== */
  var api = {
    version: '1.0',
    attachCaseDetail: attachCaseDetail,
    generateScript: generateScript,
    playScript: playScript,
    stop: doStop,
    isPlaying: isPlaying,
    state: function () { return { playing: state.playing, mode: state.mode, index: state.index, total: state.total, sentence: state.sentence, stylesInjected: injected }; },
    _core: {
      splitSentences: splitSentences,
      normalizeAnswerText: normalizeAnswerText,
      buildAskPayload: buildAskPayload,
      buildSignText: buildSignText,
      normalizeResult: normalizeResponse,
      normalizeCitations: normalizeCitations,
      normalizeMode: normalizeMode,
      estimateSpeechMs: estimateSpeechMs,
      signFailureText: signFailureText,
      modeLabel: modeLabel,
      DEFAULT_QUESTION: DEFAULT_QUESTION,
      MAX_SENTENCES: MAX_SENTENCES,
      MAX_SENT_LEN: MAX_SENT_LEN
    },
    _state: state
  };
  G.XZAvatarGuide = api;
  if (typeof module !== 'undefined' && module.exports) module.exports = api;
})();
