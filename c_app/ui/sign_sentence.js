/* sign_sentence.js - 犀照「手语句子级 3D 数字人引擎」前端（UMD：桌面 c_app + 闻简通用，Node 可 require）
 *
 * 导出：
 *   浏览器 window.XZSignSentence = { ... }；Node module.exports = { ... }
 * 依赖（均按需探测，缺失时明确报错、不静默成功）：
 *   - XZSignAvatar（sign_avatar.js）：playWord / playText / stop / setSpeed / on / hasAction /
 *     actionForWord / saveCustomAction / createEngine；
 *   - XZSignDictionary（sign_dictionary.js）：词典拼音（用于 fingerspell 字母指语）；
 *   - XZ_SIGN_FINGERSPELL（sign_fingerspell_data.js，可选）：A–Z 示意手型；
 *   - XZAvatar（avatar3d.js）：setSignPose / clearSign / setEmotion（仅表情标记尝试设置，缺失时降级为事件/字幕标记）；
 *   - 后端路由 POST /sign/lang（xz_signlang.c，由主线程接入）。
 *
 * API（均可注入依赖便于测试）：
 *   requestGloss(text, opts) -> Promise<glossResponse>
 *       POST /sign/lang（或 opts.glossProvider(text, opts) 注入）；返回后端 JSON 或
 *       {ok:false, tool:'sign_lang', code:'NO_INPUT|BAD_REQUEST|HTTP_xxx|BAD_RESPONSE|NETWORK|GLOSS_PROVIDER_ERROR', message}。
 *   plan(glossInput, opts) / _core.plan：纯逻辑，把 gloss+expression 组装成播放计划：
 *       { ok, expression, items:[{index,word,source,type,emotion,effectiveEmotion,note,useFingerspell,
 *         pinyin,letters,actionAvailable,strategy:'action'|'fingerspell'|'text'|'skip',skip,skipReason}],
 *         playableCount, skippedCount, unknownCount, filteredCount, markers:[{index,word,emotion,scope}] }
 *       未知词策略：unknown -> skip 并记录；sign/number/name 无动作 -> 若有拼音且指语手型可用走 fingerspell，
 *       否则 strategy='text'（交由引擎 playText 内置回退）；fingerspell -> 指语（无指语手型时回退 action/playText）。
 *   playSentence(textOrGloss, opts) -> Promise<result>
 *       textOrGloss 可为中文文本（先 requestGloss）、含 gloss 的对象、或 gloss 数组；opts.gloss 可直接给。
 *       opts: {gloss, case_id|caseId, max_tokens, speed, engine, engineApi, avatar, dict, fingerspell,
 *              hasAction, extraActions, autoRegisterExtra, fetchImpl, glossProvider, baseUrl}
 *       顺序驱动 3D 数字人（逐词 engine.playWord / 指语动作 / playText 回退），按 emotion 设置表情标记（若有接口）
 *       并在结束复位；通过 onEvent(cb) 发出 {type:'gloss'|'plan'|'word'|'emotion'|'played'|'skip'|'done'|'error', data, t}。
 *   stop()：停止当前句播放（调用引擎 stop 并标记停止）。
 *   onEvent(cb) -> unsubscribe：订阅句子级事件。
 *   setSpeed(x)：设置后续/当前播放速度（0.25~3，夹取）。
 *   availableExtra() / hasExtra(word)：高频刑侦/应急扩展动作词表（sign_sentence_data.js）。
 *   registerExtraActions(engineOrAvatar, extra) -> {ok, registered, registeredWords, failed, skipped}
 *       通过 XZSignAvatar.saveCustomAction(word, action, {source}) 把扩展动作注册进现有引擎（自定义动作优先于内置/别名）。
 *   _core：{plan, pinyinOf, canFingerspell, buildFingerspellAction, mapEmotion, normEmotion, normType, isPunctOnly, DEFAULTS}
 *
 * 表情映射（仅当 avatar.setEmotion 存在时调用，否则只发 emotion 事件/字幕标记）：
 *   neutral->'neutral', question->'surprised', negation->'serious', emphasis->'serious'；结束后复位 'neutral'。
 *
 * 限制：手语译写与 3D 示意动作均为辅助参考，须以通用手语规范为准；不生成语音/TTS。 */
(function (root, factory) {
  'use strict';
  var api = factory(root);
  if (typeof module !== 'undefined' && module.exports) module.exports = api;
  if (root) { try { root.XZSignSentence = api; } catch (e) {} }
})(typeof window !== 'undefined' ? window : (typeof globalThis !== 'undefined' ? globalThis : this), function (root) {
  'use strict';

  var VERSION = '1.0';
  var DEFAULT_BASE = 'http://127.0.0.1:8766';
  var TYPES = { sign: 1, fingerspell: 1, number: 1, name: 1, unknown: 1 };
  var EMOS = { neutral: 1, question: 1, negation: 1, emphasis: 1 };
  var DEFAULTS = { max_tokens: 4096, speed: 1 };

  /* ================================================================== */
  /* 小工具                                                              */
  /* ================================================================== */
  function isArr(a) { return Object.prototype.toString.call(a) === '[object Array]'; }
  function hasOwn(o, k) { return Object.prototype.hasOwnProperty.call(o, k); }
  function trimStr(v) { return (v == null ? '' : String(v)).replace(/^\s+|\s+$/g, ''); }
  function errText(e) { return String((e && e.message) ? e.message : e); }
  function clamp(v, a, b) { return v < a ? a : (v > b ? b : v); }
  function clampSpeed(s) { s = +s; if (!isFinite(s) || s <= 0) return 1; return clamp(s, 0.25, 3); }
  function normType(t) {
    t = trimStr(t).toLowerCase();
    return hasOwn(TYPES, t) ? t : 'sign';
  }
  function normEmotion(e) {
    e = trimStr(e).toLowerCase();
    return hasOwn(EMOS, e) ? e : 'neutral';
  }
  var PUNCT_RE = /^[\s!-\/:-@\[-`{-~，。．、；：！？…—－·、「」『』《》〈〉（）【】〔〕“”‘’"'.,;:!?()\[\]{}\-~_\/\\]+$/;
  function isPunctOnly(s) {
    s = s == null ? '' : String(s);
    if (!trimStr(s)) return true;
    return PUNCT_RE.test(s);
  }
  function mapEmotion(emotion) {
    emotion = normEmotion(emotion);
    if (emotion === 'question') return 'surprised';
    if (emotion === 'negation' || emotion === 'emphasis') return 'serious';
    return 'neutral';
  }

  function getDictFromRoot() {
    if (root && root.XZSignDictionary) return root.XZSignDictionary;
    if (typeof require === 'function') {
      try { return require('./sign_dictionary.js'); } catch (e) {}
    }
    return null;
  }
  function getFSFromRoot() {
    if (root && root.XZ_SIGN_FINGERSPELL) return root.XZ_SIGN_FINGERSPELL;
    if (typeof require === 'function') {
      try { return require('./sign_fingerspell_data.js'); } catch (e) {}
    }
    return null;
  }
  function getEngineApiFromRoot() {
    if (root && root.XZSignAvatar) return root.XZSignAvatar;
    if (typeof require === 'function') {
      try { return require('./sign_avatar.js'); } catch (e) {}
    }
    return null;
  }
  function getAvatarFromRoot() {
    return (root && root.XZAvatar) ? root.XZAvatar : null;
  }

  /* 词典拼音 -> 去声调字母串（只保留 a-z） */
  function pinyinOf(word, dict) {
    var w = trimStr(word);
    if (!w) return '';
    if (/^[A-Za-z ]+$/.test(w)) return w.toLowerCase().replace(/[^a-z]/g, '');
    var d = dict || getDictFromRoot();
    if (d && typeof d.get === 'function') {
      try {
        var e = d.get(w);
        if (e && e.pinyin) return String(e.pinyin).toLowerCase().replace(/[^a-z]/g, '');
      } catch (e2) {}
    }
    return '';
  }

  function canFingerspell(letters, FS) {
    if (!letters) return false;
    if (!FS || !FS.letters || typeof FS.letters !== 'object') return false;
    for (var i = 0; i < letters.length; i++) {
      if (FS.letters[letters.charAt(i).toUpperCase()]) return true;
    }
    return false;
  }

  /* 由 A–Z 指语手型数据拼出单个词的连续 steps 动作（与闻简 sign_avatar.js 的指语拼装算法一致） */
  function buildFingerspellAction(word, letters, FS) {
    if (!letters || !FS || !FS.letters) return null;
    var steps = [], t = 0, used = [];
    for (var i = 0; i < letters.length; i++) {
      var ch = letters.charAt(i).toUpperCase();
      var la = FS.letters[ch];
      if (!la || !isArr(la.steps) || !la.steps.length) continue;
      var ldur = la.durationMs > 0 ? la.durationMs : 700;
      for (var k = 0; k < la.steps.length; k++) {
        var st = la.steps[k];
        var cp = { t0: st.t0 + t, t1: st.t1 + t };
        if (st.r != null) cp.r = st.r;
        if (st.l != null) cp.l = st.l;
        if (st.head != null) cp.head = st.head;
        if (st.spine != null) cp.spine = st.spine;
        steps.push(cp);
      }
      t += ldur;
      used.push(ch);
    }
    if (!steps.length) return null;
    steps.push({ t0: t, t1: t + 200 });
    t += 200;
    return {
      word: String(word || ''), desc: '拼音字母指语（示意手型）：' + used.join('·'), durationMs: t,
      expression: 'neutral', steps: steps, _fingerspell: used.join('')
    };
  }

  /* ================================================================== */
  /* 扩展动作（高频刑侦/应急词）                                           */
  /* ================================================================== */
  function normalizeExtra(x) {
    if (!x) return { actions: {}, aliases: {}, version: '' };
    if (x.actions && typeof x.actions === 'object') {
      return { actions: x.actions, aliases: (x.aliases && typeof x.aliases === 'object') ? x.aliases : {}, version: x.version || '' };
    }
    return { actions: x, aliases: {}, version: '' };
  }
  function defaultExtra() {
    if (root && root.XZ_SIGN_SENTENCE_EXTRA_ACTIONS) {
      return normalizeExtra({
        actions: root.XZ_SIGN_SENTENCE_EXTRA_ACTIONS,
        aliases: root.XZ_SIGN_SENTENCE_EXTRA_ALIASES || {},
        version: root.XZ_SIGN_SENTENCE_EXTRA_VERSION || ''
      });
    }
    if (typeof require === 'function') {
      try { return normalizeExtra(require('./sign_sentence_data.js')); } catch (e) {}
    }
    return { actions: {}, aliases: {}, version: '' };
  }
  function resolveExtra(opts) {
    if (opts && opts.extraActions === false) return { actions: {}, aliases: {}, version: '' };
    if (opts && opts.extraActions && typeof opts.extraActions === 'object') return normalizeExtra(opts.extraActions);
    return defaultExtra();
  }
  function extraHas(extra, word) {
    if (!extra || !extra.actions) return false;
    var w = trimStr(word);
    if (!w) return false;
    if (hasOwn(extra.actions, w)) return true;
    if (extra.aliases && hasOwn(extra.aliases, w)) {
      var target = extra.aliases[w];
      if (hasOwn(extra.actions, target)) return true;
    }
    return false;
  }
  function availableExtra(opts) {
    var ex = resolveExtra(opts || {});
    var words = Object.keys(ex.actions || {});
    return { version: ex.version || '', count: words.length, words: words, aliases: ex.aliases || {} };
  }
  function hasExtra(word, opts) {
    return extraHas(resolveExtra(opts || {}), word);
  }

  /* 把扩展动作注册进现有引擎（优先 XZSignAvatar.saveCustomAction；自定义动作优先于内置/别名/词典） */
  function registerExtraActions(target, extra, opts) {
    opts = opts || {};
    var ex = normalizeExtra(extra || defaultExtra());
    var actions = ex.actions || {};
    var aliases = ex.aliases || {};
    var out = { ok: false, registered: 0, registeredWords: [], failed: [], skipped: [] };
    if (!target || typeof target.saveCustomAction !== 'function') {
      out.error = 'target 不支持 saveCustomAction（请传入 XZSignAvatar 或含该方法的对象）';
      return out;
    }
    function reg(word, action) {
      var res;
      try {
        res = target.saveCustomAction(word, action, { source: opts.source || 'sentence_extra' });
      } catch (e) {
        out.failed.push({ word: word, error: errText(e) });
        return;
      }
      if (res && res.ok) { out.registered++; out.registeredWords.push(word); }
      else out.failed.push({ word: word, error: (res && res.error) || 'save_failed' });
    }
    var k;
    for (k in actions) if (hasOwn(actions, k)) {
      if (actions[k]) reg(k, actions[k]);
    }
    for (k in aliases) if (hasOwn(aliases, k)) {
      var t = aliases[k];
      if (hasOwn(actions, t) && actions[t]) {
        var copy;
        try { copy = JSON.parse(JSON.stringify(actions[t])); } catch (e) { copy = null; }
        if (copy) { copy.word = k; reg(k, copy); }
        else out.skipped.push(k);
      } else out.skipped.push(k);
    }
    out.ok = out.failed.length === 0;
    return out;
  }

  /* ================================================================== */
  /* gloss 请求                                                          */
  /* ================================================================== */
  function normalizeGlossResponse(o) {
    if (!o || typeof o !== 'object') {
      return { ok: false, tool: 'sign_lang', code: 'BAD_RESPONSE', message: 'gloss 返回不是对象', gloss: [], expression: 'neutral' };
    }
    if (o.ok === false) {
      return {
        ok: false, tool: o.tool || 'sign_lang', code: o.code || 'GLOSS_ERROR',
        message: o.message || '手语译写失败', gloss: [], expression: 'neutral'
      };
    }
    if (o.ok !== true && !isArr(o.gloss)) {
      return { ok: false, tool: 'sign_lang', code: 'BAD_RESPONSE', message: 'gloss 返回缺少 ok/gloss 字段', gloss: [], expression: 'neutral' };
    }
    if (o.ok === true && !isArr(o.gloss)) {
      return { ok: false, tool: 'sign_lang', code: 'BAD_RESPONSE', message: 'gloss 返回缺少 gloss 数组', gloss: [], expression: 'neutral' };
    }
    var out = {};
    for (var k in o) if (hasOwn(o, k)) out[k] = o[k];
    out.ok = true;
    out.tool = out.tool || 'sign_lang';
    out.gloss = o.gloss;
    out.expression = normEmotion(o.expression);
    return out;
  }

  function apiBaseOf(opts) {
    opts = opts || {};
    var b = opts.baseUrl || (root && root.__xzApiBase) || DEFAULT_BASE;
    return String(b).replace(/\/+$/, '');
  }

  function requestGloss(text, opts) {
    opts = opts || {};
    var t = trimStr(text);
    return new Promise(function (resolve) {
      if (!t) {
        resolve({ ok: false, tool: 'sign_lang', code: 'NO_INPUT', message: '输入文本为空：请提供需要转写为手语 gloss 的中文句子' });
        return;
      }
      if (typeof opts.glossProvider === 'function') {
        try {
          var r = opts.glossProvider(t, opts);
          if (r && typeof r.then === 'function') {
            r.then(function (v) { resolve(normalizeGlossResponse(v)); }, function (e) {
              resolve({ ok: false, tool: 'sign_lang', code: 'GLOSS_PROVIDER_ERROR', message: 'glossProvider 失败：' + errText(e) });
            });
          } else resolve(normalizeGlossResponse(r));
        } catch (e) {
          resolve({ ok: false, tool: 'sign_lang', code: 'GLOSS_PROVIDER_ERROR', message: 'glossProvider 异常：' + errText(e) });
        }
        return;
      }
      var payload = { text: t };
      var cid = opts.case_id != null ? opts.case_id : opts.caseId;
      if (cid != null && cid !== '') payload.case_id = String(cid);
      payload.options = { max_tokens: opts.max_tokens != null && isFinite(+opts.max_tokens) ? +opts.max_tokens : DEFAULTS.max_tokens };
      var url = apiBaseOf(opts) + '/sign/lang';
      var body;
      try { body = JSON.stringify(payload); } catch (e0) {
        resolve({ ok: false, tool: 'sign_lang', code: 'BAD_REQUEST', message: '请求序列化失败：' + errText(e0) });
        return;
      }
      function finishHttp(status, okHttp, txt) {
        var o = null;
        try { o = txt ? JSON.parse(txt) : null; } catch (e1) { o = null; }
        if (!okHttp) {
          var msg = (o && (o.message || o.error)) ? (o.message || o.error) : String(txt || '').slice(0, 200);
          resolve({ ok: false, tool: 'sign_lang', code: 'HTTP_' + status, message: 'HTTP ' + status + '：' + msg });
          return;
        }
        if (!o || typeof o !== 'object') {
          resolve({ ok: false, tool: 'sign_lang', code: 'BAD_RESPONSE', message: '后端返回不是合法 JSON：' + String(txt || '').slice(0, 200) });
          return;
        }
        resolve(normalizeGlossResponse(o));
      }
      var fetchImpl = opts.fetchImpl || (typeof fetch === 'function' ? fetch : null);
      if (fetchImpl) {
        try {
          Promise.resolve(fetchImpl(url, { method: 'POST', headers: { 'Content-Type': 'application/json' }, body: body }))
            .then(function (res) {
              return res.text().then(function (txt) { finishHttp(res.status, res.ok, txt); });
            })
            .catch(function (err) {
              resolve({ ok: false, tool: 'sign_lang', code: 'NETWORK', message: '请求失败：' + errText(err) });
            });
        } catch (e2) {
          resolve({ ok: false, tool: 'sign_lang', code: 'NETWORK', message: '请求失败：' + errText(e2) });
        }
      } else if (typeof XMLHttpRequest !== 'undefined') {
        try {
          var xhr = new XMLHttpRequest();
          xhr.open('POST', url, true);
          xhr.setRequestHeader('Content-Type', 'application/json');
          xhr.onreadystatechange = function () {
            if (xhr.readyState !== 4) return;
            finishHttp(xhr.status, xhr.status >= 200 && xhr.status < 300, xhr.responseText || '');
          };
          xhr.onerror = function () {
            resolve({ ok: false, tool: 'sign_lang', code: 'NETWORK', message: '网络错误：无法连接 ' + url });
          };
          xhr.send(body);
        } catch (e3) {
          resolve({ ok: false, tool: 'sign_lang', code: 'NETWORK', message: '请求失败：' + errText(e3) });
        }
      } else {
        resolve({ ok: false, tool: 'sign_lang', code: 'NETWORK', message: '当前环境不支持 fetch/XHR，无法请求 ' + url });
      }
    });
  }

  /* ================================================================== */
  /* 播放计划（纯逻辑）                                                   */
  /* ================================================================== */
  function plan(input, opts) {
    opts = opts || {};
    var glossArr = null, exprIn = '';
    if (isArr(input)) { glossArr = input; exprIn = opts.expression || 'neutral'; }
    else if (input && typeof input === 'object') {
      glossArr = input.gloss;
      exprIn = input.expression != null ? input.expression : (opts.expression || 'neutral');
    }
    if (!isArr(glossArr) || !glossArr.length) {
      return {
        ok: false, code: 'EMPTY_GLOSS', error: '没有可用的手语词（gloss 为空）', expression: normEmotion(exprIn),
        items: [], playableCount: 0, skippedCount: 0, unknownCount: 0, filteredCount: 0, markers: []
      };
    }
    var expression = normEmotion(exprIn);
    var dict = opts.dict || getDictFromRoot();
    var FS = opts.fingerspell || getFSFromRoot();
    var extra = resolveExtra(opts);
    var items = [], markers = [], filtered = 0;
    var playableCount = 0, skippedCount = 0, unknownCount = 0;

    function checkAction(word) {
      if (extraHas(extra, word)) return true;
      if (typeof opts.hasAction === 'function') { try { return !!opts.hasAction(word); } catch (e0) {} return false; }
      var api = opts.engineApi || getEngineApiFromRoot();
      if (api && typeof api.hasAction === 'function') { try { return !!api.hasAction(word); } catch (e1) {} }
      if (opts.engine && typeof opts.engine.hasAction === 'function') { try { return !!opts.engine.hasAction(word); } catch (e2) {} }
      return false;
    }

    for (var i = 0; i < glossArr.length; i++) {
      var raw = glossArr[i];
      if (!raw || typeof raw !== 'object') { filtered++; continue; }
      var word = trimStr(raw.word != null ? raw.word : raw.text);
      if (!word || isPunctOnly(word)) { filtered++; continue; }
      var type = normType(raw.type);
      var emo = normEmotion(raw.emotion);
      var source = trimStr(raw.source);
      var note = trimStr(raw.note);
      var pinyin = pinyinOf(word, dict);
      var letters = '';
      var useFingerspell = false;
      var actionAvailable = checkAction(word);
      var strategy = 'skip';
      var skip = false;
      var skipReason = '';
      var fsOk = false;
      if (type === 'fingerspell' || type === 'name') {
        letters = pinyin;
        useFingerspell = (type === 'fingerspell');
        fsOk = canFingerspell(letters, FS);
      } else if (type === 'sign' || type === 'number' || type === 'unknown') {
        /* sign/number 无动作时也允许以拼音指语回退（字母/拼音可拼），未知词策略见下 */
        letters = pinyin;
        fsOk = canFingerspell(letters, FS);
      }
      if (type === 'unknown') {
        strategy = 'skip';
        skip = true;
        skipReason = 'unknown_type';
        unknownCount++;
      } else if (type === 'fingerspell') {
        if (fsOk) strategy = 'fingerspell';
        else if (actionAvailable) { strategy = 'action'; useFingerspell = false; }
        else strategy = 'text';
      } else if (actionAvailable) {
        strategy = 'action';
        useFingerspell = false;
      } else if (fsOk) {
        strategy = 'fingerspell';
        useFingerspell = true;
      } else {
        strategy = 'text';
      }
      if (skip) skippedCount++; else playableCount++;
      var effectiveEmotion = emo !== 'neutral' ? emo : expression;
      var idx = items.length;
      items.push({
        index: idx, word: word, source: source, type: type, emotion: emo, effectiveEmotion: effectiveEmotion,
        note: note, useFingerspell: useFingerspell, pinyin: pinyin, letters: letters,
        actionAvailable: !!actionAvailable, strategy: strategy, skip: skip, skipReason: skipReason
      });
      if (emo !== 'neutral') markers.push({ index: idx, word: word, emotion: emo, scope: 'word' });
    }
    if (!items.length) {
      return {
        ok: false, code: 'EMPTY_GLOSS', error: 'gloss 中没有有效的可播放词项（全部为空或标点）', expression: expression,
        items: [], playableCount: 0, skippedCount: 0, unknownCount: 0, filteredCount: filtered, markers: []
      };
    }
    if (expression !== 'neutral') markers.unshift({ index: -1, word: '', emotion: expression, scope: 'sentence' });
    return {
      ok: true, expression: expression, items: items,
      playableCount: playableCount, skippedCount: skippedCount, unknownCount: unknownCount,
      filteredCount: filtered, markers: markers
    };
  }

  /* ================================================================== */
  /* 播放驱动                                                           */
  /* ================================================================== */
  var _listeners = [];
  var _seq = 0;
  var _active = null;
  var _speed = DEFAULTS.speed;

  function emit(type, data) {
    var evt = { type: type, data: data == null ? null : data, t: Date.now() };
    var copy = _listeners.slice();
    for (var i = 0; i < copy.length; i++) {
      try { copy[i](evt); } catch (e) {}
    }
  }
  function onEvent(cb) {
    if (typeof cb !== 'function') return function () {};
    _listeners.push(cb);
    return function () {
      var k = _listeners.indexOf(cb);
      if (k >= 0) _listeners.splice(k, 1);
    };
  }

  function setSpeed(s) {
    _speed = clampSpeed(s);
    return _speed;
  }

  function resolveEngine(opts, api) {
    if (opts.engine) return opts.engine;
    if (api && typeof api.playWord === 'function') return api;
    if (opts.avatar && api && typeof api.createEngine === 'function') {
      try { return api.createEngine({ avatar: opts.avatar }); } catch (e) {}
    }
    return null;
  }

  function applyAvatarEmotion(avatar, emotion, opts) {
    if (!avatar || typeof avatar.setEmotion !== 'function') return false;
    try { avatar.setEmotion(mapEmotion(emotion)); return true; } catch (e) {}
    return false;
  }

  function playSentence(textOrGloss, opts) {
    opts = opts || {};
    var session = { id: ++_seq, cancelled: false, done: false, engine: null, finish: null };
    if (_active && _active.finish && !_active.done) {
      try { _active.cancelled = true; if (_active.engine && typeof _active.engine.stop === 'function') _active.engine.stop(); } catch (e) {}
      try { _active.finish({ ok: true, stopped: true, played: [], skipped: [], unknown: [], items: [], superseded: true }); } catch (e2) {}
    }
    _active = session;

    return new Promise(function (resolve) {
      var api = opts.engineApi || getEngineApiFromRoot();
      var engine = resolveEngine(opts, api);
      var avatar = opts.avatar || getAvatarFromRoot();
      var speed = opts.speed != null ? clampSpeed(opts.speed) : _speed;
      var played = [], skipped = [], skippedReasons = [];
      var text = '';
      var curEmotion = 'neutral';
      var emotionTouched = false;
      var finished = false;

      function finishEventsAndResolve(result) {
        if (session.done) return;
        session.done = true;
        if (_active === session) _active = null;
        if (emotionTouched) {
          applyAvatarEmotion(avatar, 'neutral', opts);
          curEmotion = 'neutral';
        }
        if (result && result.ok) emit('done', result);
        else emit('error', result || { ok: false });
        resolve(result);
      }
      session.finish = finishEventsAndResolve;
      session.engine = engine;


      /* 1) 取得 gloss */
      var glossPromise;
      if (opts.gloss && typeof opts.gloss === 'object') {
        glossPromise = Promise.resolve(normalizeGlossResponse(opts.gloss));
      } else if (textOrGloss && typeof textOrGloss === 'object' && !isArr(textOrGloss) &&
                 (isArr(textOrGloss.gloss) || (textOrGloss.gloss && typeof textOrGloss.gloss === 'object' && isArr(textOrGloss.gloss.gloss)))) {
        var gObj = isArr(textOrGloss.gloss) ? textOrGloss : textOrGloss.gloss;
        glossPromise = Promise.resolve(normalizeGlossResponse(gObj));
      } else if (isArr(textOrGloss)) {
        glossPromise = Promise.resolve({ ok: true, tool: 'sign_lang', gloss: textOrGloss, expression: opts.expression || 'neutral' });
      } else if (typeof textOrGloss === 'string') {
        text = trimStr(textOrGloss);
        glossPromise = requestGloss(textOrGloss, opts);
      } else {
        finishEventsAndResolve({
          ok: false, error: 'BAD_REQUEST', code: 'BAD_REQUEST', stage: 'input',
          message: '缺少输入：请传入中文文本、含 gloss 的对象或 gloss 数组',
          played: [], skipped: [], unknown: []
        });
        return;
      }

      glossPromise.then(function (g) {
        if (session.cancelled) { finishEventsAndResolve({ ok: true, stopped: true, played: played.slice(), skipped: skipped.slice(), unknown: [], items: [] }); return; }
        if (!g || g.ok !== true) {
          finishEventsAndResolve({
            ok: false, error: (g && g.code) || 'GLOSS_ERROR', code: (g && g.code) || 'GLOSS_ERROR', stage: 'gloss',
            message: (g && g.message) || '手语译写失败', played: [], skipped: [], unknown: []
          });
          return;
        }
        text = trimStr(text || g.text || '');
        emit('gloss', g);

        if (!engine || typeof engine.playWord !== 'function' || typeof engine.playText !== 'function') {
          finishEventsAndResolve({
            ok: false, error: 'ENGINE_MISSING', code: 'ENGINE_MISSING', stage: 'engine',
            message: '手语演示引擎未加载（缺少 XZSignAvatar / playWord / playText）', played: [], skipped: [], unknown: []
          });
          return;
        }
        /* 2) 注册扩展动作（自定义动作优先；失败不致命，但让 plan 依据实际可播状态） */
        var regInfo = null;
        if (opts.autoRegisterExtra !== false) {
          var target = (api && typeof api.saveCustomAction === 'function') ? api : engine;
          if (target && typeof target.saveCustomAction === 'function') {
            try { regInfo = registerExtraActions(target, opts.extraActions, opts); } catch (eR) { regInfo = null; }
          }
        }
        if (typeof engine.setSpeed === 'function') { try { engine.setSpeed(speed); } catch (eS) {} }

        /* 3) 组装播放计划（扩展未成功注册到目标引擎时，不以 extra 声明假定可播） */
        var planExtra = opts.extraActions;
        if (opts.autoRegisterExtra === false) planExtra = false;
        else if (regInfo === null && typeof opts.hasAction !== 'function') planExtra = false;
        var planOpts = {
          expression: g.expression,
          dict: opts.dict, fingerspell: opts.fingerspell,
          engineApi: api, engine: engine,
          hasAction: (typeof opts.hasAction === 'function') ? opts.hasAction : null,
          extraActions: planExtra
        };
        var pl = plan(g, planOpts);
        if (!pl.ok) {
          finishEventsAndResolve({
            ok: false, error: pl.code || 'EMPTY_GLOSS', code: pl.code || 'EMPTY_GLOSS', stage: 'plan',
            message: pl.error || '播放计划为空', played: [], skipped: [], unknown: [], plan: pl
          });
          return;
        }
        emit('plan', pl);
        if (pl.playableCount === 0) {
          finishEventsAndResolve({
            ok: false, error: 'NO_PLAYABLE_WORD', code: 'NO_PLAYABLE_WORD', stage: 'plan',
            message: '没有可播放的手语词（全部为 unknown 或无法播放）',
            played: [], skipped: pl.items.map(function (x) { return x.word; }), unknown: pl.items.map(function (x) { return x.word; }), plan: pl
          });
          return;
        }

        /* 4) 逐词顺序播放 */
        var items = pl.items;
        var total = items.length;
        var dict = opts.dict || getDictFromRoot();
        var FS = opts.fingerspell || getFSFromRoot();

        function next(i) {
          if (session.cancelled) {
            finishEventsAndResolve({ ok: true, stopped: true, text: text, expression: pl.expression, played: played.slice(), skipped: skipped.slice(), unknown: [], items: items, plan: pl });
            return;
          }
          if (i >= items.length) {
            finishEventsAndResolve({
              ok: true, stopped: false, text: text, expression: pl.expression, plan: pl,
              played: played.slice(), skipped: skipped.slice(), skipReasons: skippedReasons.slice(), unknown: pl.items.filter(function (x) { return x.type === 'unknown'; }).map(function (x) { return x.word; })
            });
            return;
          }
          var it = items[i];
          if (it.skip) {
            skipped.push(it.word);
            skippedReasons.push({ index: i, word: it.word, reason: it.skipReason });
            emit('skip', { index: i, word: it.word, reason: it.skipReason, type: it.type });
            next(i + 1);
            return;
          }
          /* 表情标记：仅在变化时更新（有 avatar.setEmotion 才调用，否则只发事件/供字幕显示） */
          var eff = it.effectiveEmotion || 'neutral';
          if (eff !== curEmotion) {
            curEmotion = eff;
            var applied = applyAvatarEmotion(avatar, eff, opts);
            if (applied) emotionTouched = true;
            emit('emotion', {
              emotion: eff, word: it.word, index: i,
              scope: it.emotion !== 'neutral' ? 'word' : 'sentence',
              avatarApplied: !!applied
            });
          }
          emit('word', {
            index: i, position: i + 1, total: total, word: it.word, type: it.type,
            strategy: it.strategy, emotion: eff, source: it.source
          });
          var p;
          try {
            if (it.strategy === 'fingerspell') {
              var fsAction = buildFingerspellAction(it.word, it.letters || pinyinOf(it.word, dict), FS);
              var regFs = false;
              if (fsAction && api && typeof api.saveCustomAction === 'function') {
                try {
                  var rr = api.saveCustomAction(it.word, fsAction, { source: 'fingerspell' });
                  regFs = !!(rr && rr.ok);
                } catch (eF) { regFs = false; }
              }
              if (regFs) p = engine.playWord(it.word, { speed: speed });
              else if (it.actionAvailable) p = engine.playWord(it.word, { speed: speed });
              else p = engine.playText(it.word, { speed: speed });
            } else if (it.strategy === 'action') {
              p = engine.playWord(it.word, { speed: speed });
            } else {
              p = engine.playText(it.word, { speed: speed });
            }
          } catch (ePlay) {
            finishEventsAndResolve({
              ok: false, error: 'PLAYBACK_ERROR', code: 'PLAYBACK_ERROR', stage: 'play', word: it.word,
              message: '播放异常：' + errText(ePlay), text: text, played: played.slice(), skipped: skipped.slice(), unknown: [], plan: pl
            });
            return;
          }
          Promise.resolve(p).then(function (res) {
            if (session.cancelled) {
              finishEventsAndResolve({ ok: true, stopped: true, text: text, expression: pl.expression, played: played.slice(), skipped: skipped.slice(), unknown: [], items: items, plan: pl });
              return;
            }
            if (res && res.ok) {
              played.push(it.word);
              emit('played', { index: i, word: it.word, strategy: it.strategy, result: res });
              next(i + 1);
              return;
            }
            var err = (res && res.error) || 'play_failed';
            if (err === 'no_action' || err === 'no_playable_word') {
              /* 单词语义缺失：跳过该词并继续整句（透明记录） */
              skipped.push(it.word);
              skippedReasons.push({ index: i, word: it.word, reason: err });
              emit('skip', { index: i, word: it.word, reason: err, type: it.type });
              next(i + 1);
              return;
            }
            finishEventsAndResolve({
              ok: false, error: err === 'avatar_not_ready' ? 'AVATAR_NOT_READY' : 'PLAYBACK_FAILED', code: err,
              stage: 'play', word: it.word,
              message: (res && res.message) || ('播放失败：' + err),
              text: text, played: played.slice(), skipped: skipped.slice(), unknown: [], plan: pl
            });
          }, function (eRej) {
            finishEventsAndResolve({
              ok: false, error: 'PLAYBACK_ERROR', code: 'PLAYBACK_ERROR', stage: 'play', word: it.word,
              message: '播放异常：' + errText(eRej), text: text, played: played.slice(), skipped: skipped.slice(), unknown: [], plan: pl
            });
          });
        }
        next(0);
      }, function (ePromise) {
        finishEventsAndResolve({
          ok: false, error: 'GLOSS_ERROR', code: 'GLOSS_ERROR', stage: 'gloss',
          message: '手语译写异常：' + errText(ePromise), played: [], skipped: [], unknown: []
        });
      });
    });
  }

  function stop() {
    var s = _active;
    if (!s || s.done) {
      return { ok: true, stopped: false };
    }
    s.cancelled = true;
    try { if (s.engine && typeof s.engine.stop === 'function') s.engine.stop(); } catch (e) {}
    if (typeof s.finish === 'function') {
      try { s.finish({ ok: true, stopped: true, played: [], skipped: [], unknown: [] }); } catch (e2) {}
    }
    return { ok: true, stopped: true };
  }

  /* ================================================================== */
  /* 导出                                                                */
  /* ================================================================== */
  var api = {
    version: VERSION,
    DISCLAIMER: '手语译写与 3D 示意动作均为辅助参考，须以通用手语规范为准；不生成语音。',
    requestGloss: requestGloss,
    plan: plan,
    playSentence: playSentence,
    stop: stop,
    onEvent: onEvent,
    setSpeed: setSpeed,
    registerExtraActions: registerExtraActions,
    availableExtra: availableExtra,
    hasExtra: hasExtra,
    _core: {
      plan: plan,
      pinyinOf: pinyinOf,
      canFingerspell: canFingerspell,
      buildFingerspellAction: buildFingerspellAction,
      mapEmotion: mapEmotion,
      normEmotion: normEmotion,
      normType: normType,
      isPunctOnly: isPunctOnly,
      normalizeGlossResponse: normalizeGlossResponse,
      normalizeExtra: normalizeExtra,
      DEFAULTS: DEFAULTS
    }
  };
  return api;
});
