/* accessibility_loop.js - 犀照「无障碍双向询问闭环」面板（手语 · 全双工实时语音 · 3D 数字人）
 * 导出：浏览器 window.XZAccessibilityLoop；Node module.exports（纯逻辑 + 可注入 mock 的异步编排可 require 单测）
 *
 * 定位：把已有的共享能力串成一个可真实使用的询问室双向沟通面板（聋哑/听障人士 ↔ 办案人员），不修改任何已有文件：
 *   - 办案人员 → 听障者：
 *       文本输入（或直接开启全双工实时语音说） → POST /nlu/parse 大模型语义整理（失败回退原文并如实标注）
 *       → XZSignAvatar.playText 在 3D 数字人上逐词演示手语（XZSignDictionary 词典 + 内置/校准动作模板）
 *       → XZDuplexVoice.speak 同步全双工实时语音读出（可选，失败不影响手语演示）
 *   - 听障者 → 办案人员：
 *       文字输入 / 手语词序列（如「手语词：帮助 谢谢 水」，或从 XZMultimodalGesture 已绑定已校准词填入）
 *       → POST /multimodal/understand（带 signs 手语词与文本，由大模型整理为通顺陈述/意图；失败回退原文并标注）
 *       → XZDuplexVoice.speak 用豆包全双工实时语音“说”给办案人员（不使用任何 TTS）
 *   - 对话记录时间线：方向、时间、来源模态、模型整理结果、手语缺失词、语音/手语错误，全部 textContent 渲染防 XSS；
 *       支持清空、复制、下载 .txt/.md。
 *
 * 重要约定：
 *   - 全双工实时语音为豆包 Seeduplex 端到端实时语音（window.XZDuplexVoice），不走系统语音合成/TTS；
 *   - 依赖缺失（XZSignAvatar / XZDuplexVoice / XZSignDictionary / 后端接口）一律给出明确中文提示，绝不假装成功；
 *   - 加载与 attach 时不会自动启动麦克风/摄像头；
 *   - 纯逻辑编排在 XZAccessibilityLoop._core 中导出，不依赖 DOM/网络。
 */
(function (root, factory) {
  'use strict';
  var api = factory(root);
  if (typeof module !== 'undefined' && module.exports) module.exports = api;
  if (root) { try { root.XZAccessibilityLoop = api; } catch (e) {} }
})(typeof window !== 'undefined' ? window : (typeof globalThis !== 'undefined' ? globalThis : this), function (root) {
  'use strict';

  var VERSION = '1.0';
  var STYLE_ID = 'xzAccessibilityLoopStyle';
  var DEFAULT_API_BASE = 'http://127.0.0.1:8766';
  var DIR_LABEL = { officer_to_deaf: '办案人员 → 听障者', deaf_to_officer: '听障者 → 办案人员' };
  var SEP_RE = /[\s,，。．\.、；;：:！!？?\?\-—~·"'“”‘’（）()\[\]【】\/|]/;
  var SIGN_DICT_NOTE = '3D 示意动画（基于通用手语词形的艺术化示意），非官方标准动作库；可由校准重录/覆盖。';

  /* ================================================================== */
  /* 基础工具（纯函数）                                                   */
  /* ================================================================== */
  function trimText(s) { return String(s == null ? '' : s).replace(/^\s+|\s+$/g, ''); }
  function isArr(a) { return Object.prototype.toString.call(a) === '[object Array]'; }
  function isObj(o) { return !!o && typeof o === 'object' && !isArr(o); }
  function clip(s, n) { s = String(s == null ? '' : s); return s.length > n ? s.slice(0, n) + '…' : s; }
  function errText(e) { return (e && e.message) ? String(e.message) : String(e == null ? '' : e); }
  function pad2(n) { return n < 10 ? '0' + n : String(n); }
  function fmtTime(ts) {
    var d = new Date(ts || Date.now());
    return pad2(d.getHours()) + ':' + pad2(d.getMinutes()) + ':' + pad2(d.getSeconds());
  }
  function fmtDateTime(ts) {
    var d = new Date(ts || Date.now());
    return d.getFullYear() + '-' + pad2(d.getMonth() + 1) + '-' + pad2(d.getDate()) + ' ' +
      pad2(d.getHours()) + ':' + pad2(d.getMinutes()) + ':' + pad2(d.getSeconds());
  }
  function uniquePush(arr, v) {
    v = trimText(v);
    if (!v) return;
    if (arr.indexOf(v) < 0) arr.push(v);
  }
  function hasOwn(o, k) { return Object.prototype.hasOwnProperty.call(o, k); }

  /* ================================================================== */
  /* 纯逻辑编排（_core 导出，不依赖 DOM/网络）                             */
  /* ================================================================== */

  /* 组装 /nlu/parse 的 context（契约：{ case_id }） */
  function composeNluContext(caseId) {
    return { case_id: String(caseId == null ? '' : caseId) };
  }

  /* 手语词序列切分：支持字符串（「帮助 谢谢 水」「手语词：帮助 谢谢 水」）或数组（字符串/对象） */
  function splitSignTokens(input) {
    var out = [];
    function pushWord(w) {
      w = trimText(w);
      if (w) out.push(w);
    }
    if (isArr(input)) {
      for (var i = 0; i < input.length; i++) {
        var it = input[i];
        if (typeof it === 'string') pushWord(it);
        else if (it && typeof it === 'object') pushWord(it.word != null ? it.word : (it.text != null ? it.text : it.label));
      }
      return out;
    }
    var s = trimText(input);
    if (!s) return out;
    /* 去掉常见前缀标注（大小写不敏感）：手语词：/手语：/signs: */
    s = s.replace(/^\s*(?:手语词|手语|signs?)\s*[:：]\s*/i, '');
    var parts = s.split(SEP_RE);
    for (var k = 0; k < parts.length; k++) pushWord(parts[k]);
    return out;
  }

  /* 从 NLU 结果提取“整理文本”：优先模型额外给出的 normalized_text；否则按句子语义单元拼接；再退原文 */
  function normalizeNluText(nlu, originalText) {
    var orig = trimText(originalText);
    var out = { text: orig, source: 'original' };
    if (!isObj(nlu) || nlu.ok === false) return out;
    var cand = '';
    if (typeof nlu.normalized_text === 'string' && trimText(nlu.normalized_text)) {
      cand = trimText(nlu.normalized_text); out.source = 'normalized_text';
    } else if (typeof nlu.normalizedText === 'string' && trimText(nlu.normalizedText)) {
      cand = trimText(nlu.normalizedText); out.source = 'normalized_text';
    }
    if (!cand && isArr(nlu.sentences) && nlu.sentences.length) {
      var arr = [];
      for (var i = 0; i < nlu.sentences.length; i++) {
        var st = nlu.sentences[i];
        var t = st && typeof st === 'object' ? trimText(st.text) : trimText(st);
        if (t) arr.push(t);
      }
      if (arr.length) { cand = arr.join('，'); out.source = 'sentences'; }
    }
    if (!cand && typeof nlu.text === 'string' && trimText(nlu.text)) {
      cand = trimText(nlu.text); out.source = 'text';
    }
    if (cand) out.text = cand;
    return out;
  }

  /* 解析词典/动作模板缺失：
   *   input 可为 XZSignAvatar.playText 返回的 summary（{skipped, unknown, ...}）或待演示文本；
   *   opts 可注入 { avatar, segment, hasAction, dict, inDict }，缺省使用全局模块（没有则 checked=false，不臆断缺失）。
   * 返回 { missing, unknown, hint, dictHint, checked }
   */
  function parseDictMissing(input, opts) {
    opts = opts || {};
    var missing = [], unknown = [], checked = false, missingPrefix = false;
    var av = opts.avatar || (root && root.XZSignAvatar) || null;
    var dict = opts.dict || (root && root.XZSignDictionary) || null;

    function pushM(w) { uniquePush(missing, w); }
    function pushU(w) { uniquePush(unknown, w); }

    if (isObj(input)) {
      if (isArr(input.skipped)) { checked = true; for (var a = 0; a < input.skipped.length; a++) pushM(input.skipped[a]); }
      if (isArr(input.unknown)) { checked = true; for (var b = 0; b < input.unknown.length; b++) pushU(input.unknown[b]); }
    } else if (typeof input === 'string' && trimText(input)) {
      var text = trimText(input);
      /* 显式注入 hasAction/inDict 时走纯逻辑贪心匹配；否则优先使用 XZSignAvatar.segmentText 分词 */
      var seg = opts.segment || ((!opts.hasAction && !opts.inDict) && av && typeof av.segmentText === 'function'
        ? function (t) { return av.segmentText(t, opts.segOpts || {}); } : null);
      var hasAction = opts.hasAction || (av && typeof av.hasAction === 'function' ? function (w) { return !!av.hasAction(w); } : null);
      var inDict = opts.inDict || (dict && typeof dict.get === 'function' ? function (w) { return !!dict.get(w); } : null);
      if (seg) {
        checked = true;
        var toks = [];
        try { toks = seg(text) || []; } catch (e) { toks = []; }
        for (var i = 0; i < toks.length; i++) {
          var tk = toks[i];
          if (!tk || tk.separator || tk.kind === 'sep') continue;
          var w = trimText(tk.word || '');
          if (!w) continue;
          var act = (tk.hasAction != null) ? !!tk.hasAction : (hasAction ? !!hasAction(w) : true);
          if (!act) pushM(w);
          var ind = (tk.inDict != null) ? !!tk.inDict : (inDict ? !!inDict(w) : false);
          if (!ind) pushU(w);
        }
      } else if (hasAction) {
        checked = true;
        var chunks = text.split(SEP_RE);
        var maxLen = 10;
        for (var c = 0; c < chunks.length; c++) {
          var chunk = trimText(chunks[c]);
          if (!chunk) continue;
          var pos = 0, run = '';
          while (pos < chunk.length) {
            var matched = '';
            var lim = Math.min(maxLen, chunk.length - pos);
            for (var len = lim; len >= 1; len--) {
              var cand = chunk.substr(pos, len);
              if (hasAction(cand)) { matched = cand; break; }
            }
            if (matched) {
              if (run) { pushM(run); if (inDict && !inDict(run)) pushU(run); run = ''; }
              if (inDict && !inDict(matched)) pushU(matched);
              pos += matched.length;
            } else {
              run += chunk.charAt(pos);
              pos += 1;
            }
          }
          if (run) { pushM(run); if (inDict && !inDict(run)) pushU(run); }
        }
      }
    }

    var hint = '';
    if (missing.length) hint = '缺少 3D 动作模板的词（演示时跳过）：' + missing.join('、');
    var dictHint = '';
    if (unknown.length) dictHint = '通用手语词典未收录：' + unknown.join('、');
    return { missing: missing, unknown: unknown, hint: hint, dictHint: dictHint, checked: checked };
  }

  /* 办案人员 → 听障者 计划：
   *   text：原始文本；nlu：/nlu/parse 响应对象（可为空/失败）；opts：{ modelError, hasAction, inDict, segment, avatar, dict }
   *   返回 { ok, rawText, normalizedText?, signText, missingWords, missingHint, missingChecked, dictHint,
   *          usedModel, modelError, intentLabel, explanation, clarifications }
   */
  function buildOfficerToDeafPlan(text, nlu, opts) {
    opts = opts || {};
    var raw = trimText(text);
    var nluOk = isObj(nlu) && nlu.ok !== false;
    var out = {
      ok: !!raw,
      rawText: raw,
      signText: raw,
      missingWords: [],
      missingHint: '',
      dictHint: '',
      missingChecked: false,
      usedModel: false,
      modelError: '',
      intentLabel: '',
      explanation: '',
      clarifications: []
    };
    if (nluOk) {
      var nt = normalizeNluText(nlu, raw);
      out.normalizedText = nt.text;
      out.normalizedSource = nt.source;
      out.signText = nt.text || raw;
      out.usedModel = true;
      if (nlu.overall_intent && typeof nlu.overall_intent === 'object' && nlu.overall_intent.label) {
        out.intentLabel = String(nlu.overall_intent.label);
      }
      if (typeof nlu.explanation === 'string') out.explanation = trimText(nlu.explanation);
      if (isArr(nlu.clarifications)) {
        for (var i = 0; i < nlu.clarifications.length; i++) {
          var cl = trimText(nlu.clarifications[i]);
          if (cl) out.clarifications.push(cl);
        }
      }
    } else {
      out.modelError = opts.modelError || (isObj(nlu) ? String(nlu.message || nlu.error || nlu.msg || '') : '');
    }
    var miss = parseDictMissing(out.signText, opts);
    out.missingWords = miss.missing.slice();
    out.missingHint = miss.hint;
    out.dictHint = miss.dictHint;
    out.missingChecked = !!miss.checked;
    return out;
  }

  /* 听障者 → 办案人员 计划：
   *   wordsOrText：字符串（「帮助 谢谢 水」/「手语词：帮助 水」）或词数组（可含 {word, confidence, t0, t1}）
   *   返回 { ok, words, signs:[{word,confidence,t0,t1}], rawText, text }
   */
  function buildDeafToHearingPlan(wordsOrText, opts) {
    opts = opts || {};
    var words = [];
    var signs = [];
    if (isArr(wordsOrText)) {
      for (var i = 0; i < wordsOrText.length; i++) {
        var it = wordsOrText[i];
        var w = '', conf = 0.9, t0 = null, t1 = null;
        if (typeof it === 'string') w = trimText(it);
        else if (it && typeof it === 'object') {
          w = trimText(it.word != null ? it.word : (it.text != null ? it.text : it.label));
          if (it.confidence != null && isFinite(+it.confidence)) conf = Math.max(0, Math.min(1, +it.confidence));
          if (it.t0 != null && isFinite(+it.t0)) t0 = +it.t0;
          if (it.t1 != null && isFinite(+it.t1)) t1 = +it.t1;
        }
        if (!w) continue;
        words.push(w);
        var idx = words.length - 1;
        signs.push({
          word: w,
          confidence: conf,
          t0: t0 == null ? Math.round(idx * 1.2 * 100) / 100 : t0,
          t1: t1 == null ? Math.round((idx + 1) * 1.2 * 100) / 100 : t1
        });
      }
    } else {
      var toks = splitSignTokens(wordsOrText);
      for (var k = 0; k < toks.length; k++) {
        words.push(toks[k]);
        signs.push({ word: toks[k], confidence: 0.9, t0: Math.round(k * 1.2 * 100) / 100, t1: Math.round((k + 1) * 1.2 * 100) / 100 });
      }
    }
    var rawText = words.join(' ');
    return { ok: !!words.length, words: words, signs: signs, rawText: rawText, text: rawText };
  }

  /* 从 /multimodal/understand 响应推导“听障者表达的陈述句/意图”：取 meanings 中非 note 文本；否则回退原文 */
  function deriveDeafDisplayText(mmData, rawText) {
    var out = [];
    var meanings = (mmData && isArr(mmData.meanings)) ? mmData.meanings : [];
    for (var i = 0; i < meanings.length; i++) {
      var m = meanings[i];
      if (!m || typeof m !== 'object') continue;
      if (String(m.kind || '') === 'note') continue;
      var t = trimText(m.text);
      if (t && out.indexOf(t) < 0) out.push(t);
    }
    if (out.length) return { text: out.join('；'), from: 'meanings' };
    return { text: trimText(rawText), from: 'raw' };
  }

  /* 会话记录汇总（纯函数） */
  function summarizeSession(records) {
    var recs = isArr(records) ? records : [];
    var sm = {
      total: recs.length,
      officerToDeaf: 0,
      deafToOfficer: 0,
      modelUsed: 0,
      modelFailed: 0,
      speechUsed: 0,
      speechFailed: 0,
      signPlayed: 0,
      signFailed: 0,
      missingWords: [],
      errors: [],
      startedAt: 0,
      endedAt: 0
    };
    for (var i = 0; i < recs.length; i++) {
      var r = recs[i] || {};
      if (r.direction === 'deaf_to_officer') sm.deafToOfficer++;
      else sm.officerToDeaf++;
      if (r.modelUsed) sm.modelUsed++;
      else if (r.modelError) sm.modelFailed++;
      if (r.speechUsed) sm.speechUsed++;
      else if (r.speechError) sm.speechFailed++;
      if (r.direction === 'officer_to_deaf') {
        if (r.signPlayed) sm.signPlayed++;
        else if (r.signError) sm.signFailed++;
      }
      if (isArr(r.missingWords)) {
        for (var m = 0; m < r.missingWords.length; m++) uniquePush(sm.missingWords, r.missingWords[m]);
      }
      if (r.error) uniquePush(sm.errors, String(r.error));
      var ts = +r.ts || 0;
      if (ts) {
        if (!sm.startedAt || ts < sm.startedAt) sm.startedAt = ts;
        if (!sm.endedAt || ts > sm.endedAt) sm.endedAt = ts;
      }
    }
    return sm;
  }

  /* 导出会话文本（纯函数）：format = 'md' | 'txt' */
  function formatSessionExport(records, format, opts) {
    opts = opts || {};
    var recs = isArr(records) ? records : [];
    var md = String(format || 'txt').toLowerCase() === 'md';
    var sm = summarizeSession(recs);
    var lines = [];
    var caseId = String(opts.caseId == null ? '' : opts.caseId);
    if (md) {
      lines.push('# 犀照 · 无障碍双向询问记录');
      lines.push('');
      if (caseId) lines.push('- 案件：' + caseId);
      lines.push('- 导出时间：' + fmtDateTime(opts.now || Date.now()));
      lines.push('- 记录数：' + sm.total + '（办案人员→听障者 ' + sm.officerToDeaf + ' · 听障者→办案人员 ' + sm.deafToOfficer + '）');
      lines.push('- 大模型成功：' + sm.modelUsed + ' · 未用大模型/失败：' + sm.modelFailed);
      lines.push('- 手语演示成功：' + sm.signPlayed + ' · 失败：' + sm.signFailed + ' · 语音播报成功：' + sm.speechUsed + ' · 语音失败：' + sm.speechFailed);
      if (sm.missingWords.length) lines.push('- 缺失手语词：' + sm.missingWords.join('、'));
      lines.push('');
    } else {
      lines.push('犀照 · 无障碍双向询问记录');
      if (caseId) lines.push('案件：' + caseId);
      lines.push('导出时间：' + fmtDateTime(opts.now || Date.now()));
      lines.push('记录数：' + sm.total + '（办案人员→听障者 ' + sm.officerToDeaf + ' · 听障者→办案人员 ' + sm.deafToOfficer + '）');
      lines.push('大模型成功：' + sm.modelUsed + ' · 未用大模型/失败：' + sm.modelFailed);
      lines.push('手语演示成功：' + sm.signPlayed + ' · 失败：' + sm.signFailed + ' · 语音播报成功：' + sm.speechUsed + ' · 语音失败：' + sm.speechFailed);
      if (sm.missingWords.length) lines.push('缺失手语词：' + sm.missingWords.join('、'));
      lines.push('');
    }
    if (!recs.length) {
      lines.push('（暂无对话记录）');
      return lines.join('\n');
    }
    for (var i = 0; i < recs.length; i++) {
      var r = recs[i] || {};
      var dir = DIR_LABEL[r.direction] || String(r.direction || '未知方向');
      var head = (i + 1) + '. ' + fmtDateTime(r.ts) + ' · ' + dir;
      if (md) { lines.push('## ' + head); } else { lines.push('== ' + head + ' =='); }
      lines.push((md ? '- ' : '') + '原文：' + String(r.inputText == null ? '' : r.inputText));
      lines.push((md ? '- ' : '') + '展示/回复文本：' + String(r.displayText == null ? '' : r.displayText));
      if (r.direction === 'officer_to_deaf') {
        lines.push((md ? '- ' : '') + '大模型语义整理：' + (r.modelUsed
          ? ('已使用' + (r.intentLabel ? ('（意图：' + r.intentLabel + '）') : ''))
          : ('未用大模型' + (r.modelError ? ('：' + r.modelError) : ''))));
        if (r.modelSummary) lines.push((md ? '- ' : '') + '模型说明：' + r.modelSummary);
        lines.push((md ? '- ' : '') + '手语演示：' + (r.signPlayed
          ? ('已演示' + (isArr(r.missingWords) && r.missingWords.length ? ('（跳过缺失词：' + r.missingWords.join('、') + '）') : ''))
          : ('失败' + (r.signError ? ('：' + r.signError) : ''))));
      } else {
        lines.push((md ? '- ' : '') + '大模型多模态整理：' + (r.modelUsed
          ? '已使用（手语词 → 语义融合）'
          : ('未用大模型' + (r.modelError ? ('：' + r.modelError) : ''))));
        if (r.modelSummary) lines.push((md ? '- ' : '') + '模型摘要：' + r.modelSummary);
        if (r.accessibleReply) lines.push((md ? '- ' : '') + '无障碍应答建议：' + r.accessibleReply);
        if (isArr(r.words) && r.words.length) lines.push((md ? '- ' : '') + '手语词：' + r.words.join(' '));
      }
      if (r.speechError && !r.speechUsed) {
        lines.push((md ? '- ' : '') + '全双工语音：未播报（' + r.speechError + '）');
      } else if (r.speechUsed) {
        lines.push((md ? '- ' : '') + '全双工语音：已播报（豆包端到端实时语音，非 TTS）');
      } else {
        lines.push((md ? '- ' : '') + '全双工语音：未使用');
      }
      if (r.error) lines.push((md ? '- ' : '') + '错误：' + r.error);
      lines.push('');
    }
    lines.push('说明：本记录由「犀照 · 无障碍双向询问闭环」生成，手语为通用手语词形 3D 示意，语音为大模型端到端实时语音；语义整理结果仅作辅助，需人工核实。');
    return lines.join('\n');
  }

  /* ================================================================== */
  /* 模块状态                                                            */
  /* ================================================================== */
  var state = {
    caseId: '',
    records: [],
    seq: 0,
    panels: [],
    stylesInjected: false,
    lastSignWord: ''
  };

  function pickCaseId(opts) {
    opts = opts || {};
    if (opts.caseId != null && String(opts.caseId)) return String(opts.caseId);
    if (state.caseId) return state.caseId;
    try {
      if (root && root.__xzCaseId) return String(root.__xzCaseId);
      if (root && root.__xzCurrentCaseId) return String(root.__xzCurrentCaseId);
    } catch (e) {}
    return '';
  }

  /* ================================================================== */
  /* 后端接口（同源）                                                     */
  /* ================================================================== */
  function apiBase() {
    var b = '';
    try { b = (root && root.__xzApiBase) ? String(root.__xzApiBase) : ''; } catch (e) { b = ''; }
    if (!b) b = DEFAULT_API_BASE;
    return b.replace(/\/+$/, '');
  }
  function getFetch() {
    try {
      if (root && typeof root.fetch === 'function') return root.fetch;
      if (typeof fetch === 'function') return fetch;
    } catch (e) {}
    return null;
  }

  /* POST JSON，返回 { ok:true, data } 或 { ok:false, message, code?, status? }（失败的 message 一律保留后端原文） */
  async function postJson(path, payload) {
    var f = getFetch();
    if (!f) return { ok: false, message: '当前环境不支持 fetch，无法调用后端接口 ' + path };
    var resp;
    try {
      resp = await f(apiBase() + path, {
        method: 'POST',
        headers: { 'Content-Type': 'application/json' },
        body: JSON.stringify(payload || {})
      });
    } catch (e) {
      return { ok: false, message: '网络请求失败：' + errText(e) };
    }
    var text = '';
    try { text = await resp.text(); } catch (e2) { text = ''; }
    var data = null;
    if (text) { try { data = JSON.parse(text); } catch (e3) { data = null; } }
    if (!resp.ok) {
      var m1 = (data && (data.message || data.error || data.msg)) || (text ? clip(text, 160) : ('HTTP ' + resp.status));
      return { ok: false, status: resp.status, code: (data && data.code) || '', data: data || null, message: String(m1) };
    }
    if (!data || typeof data !== 'object') {
      return { ok: false, status: resp.status, message: '后端返回内容不是有效 JSON：' + clip(text, 160) };
    }
    if (data.ok === false) {
      return {
        ok: false, status: resp.status, data: data, code: String(data.code || ''),
        message: String(data.message || data.error || data.msg || '后端返回 ok=false')
      };
    }
    return { ok: true, status: resp.status, data: data };
  }

  async function callNlu(text, caseId) {
    return await postJson('/nlu/parse', { text: text, context: composeNluContext(caseId) });
  }

  async function callMultimodal(payload) {
    return await postJson('/multimodal/understand', payload);
  }

  /* ================================================================== */
  /* 手语演示失败说明                                                     */
  /* ================================================================== */
  function signFailureText(sum) {
    if (!sum || typeof sum !== 'object') return '手语演示失败（无返回结果）';
    if (sum.message) return String(sum.message);
    var e = String(sum.error || '');
    if (e === 'avatar_not_ready') return '数字人尚未就绪（XZAvatar.isReady=false 或缺少受控骨骼接口）';
    if (e === 'no_playable_word') {
      var sk = isArr(sum.skipped) ? sum.skipped : [];
      return '没有可用的 3D 动作模板' + (sk.length ? ('，缺失词：' + sk.slice(0, 20).join('、')) : '');
    }
    if (e === 'empty_text') return '演示文本为空';
    if (e === 'aborted' || e === 'stopped') return '手语演示被中止';
    return '手语演示失败：' + (e || '未知错误');
  }

  /* ================================================================== */
  /* 公开异步编排：办案人员 → 听障者                                      */
  /* ================================================================== */
  async function sendOfficerToDeaf(text, opts) {
    opts = opts || {};
    var raw = trimText(text);
    var baseOut = { ok: false, displayText: raw, signPlayed: false, speechUsed: false, modelUsed: false };
    if (!raw) {
      baseOut.error = '请输入要发送给听障者的文本';
      return baseOut;
    }
    var caseId = pickCaseId(opts);
    var rec = {
      id: 'r' + (++state.seq),
      ts: Date.now(),
      direction: 'officer_to_deaf',
      inputText: raw,
      displayText: raw,
      modelUsed: false,
      modelError: '',
      modelSummary: '',
      modelSource: '',
      intentLabel: '',
      clarifications: [],
      missingWords: [],
      missingHint: '',
      signPlayed: false,
      signError: '',
      speechUsed: false,
      speechError: '',
      error: ''
    };

    /* 1) 大模型语义整理（失败不阻塞，回退原文并如实标注） */
    var nlu = null;
    if (opts.useNlu !== false) {
      var nr = await callNlu(raw, caseId);
      if (nr.ok) {
        nlu = nr.data || {};
        nlu.ok = true;
      } else {
        rec.modelError = nr.message || '大模型语义解析失败';
      }
    } else {
      rec.modelError = '已跳过语义整理（按原文演示）';
    }

    /* 2) 生成计划（规范化文本 + 词典缺失词） */
    var plan = buildOfficerToDeafPlan(raw, nlu, { modelError: rec.modelError });
    rec.displayText = plan.signText || raw;
    rec.modelUsed = !!plan.usedModel;
    rec.modelSource = plan.normalizedSource || '';
    rec.intentLabel = plan.intentLabel || '';
    rec.modelSummary = plan.explanation || '';
    rec.clarifications = plan.clarifications ? plan.clarifications.slice() : [];
    rec.missingWords = plan.missingWords ? plan.missingWords.slice() : [];
    rec.missingHint = plan.missingHint || '';

    /* 3) 手语演示 + 4) 全双工语音同步（先发起手语，再发起语音，两者并行；结果分别如实记录） */
    var avatar = (root && root.XZSignAvatar) ? root.XZSignAvatar : null;
    var dv = (root && root.XZDuplexVoice) ? root.XZDuplexVoice : null;
    var signPromise = null;
    var signError = '';
    var speechError = '';
    var speechUsed = false;

    if (!avatar || typeof avatar.playText !== 'function') {
      signError = '3D 手语演示模块（XZSignAvatar）未加载，无法演示手语；已保留文本字幕';
    } else {
      try {
        var p0 = avatar.playText(rec.displayText, {
          onWord: function (info) {
            var w = info && info.word ? String(info.word) : '';
            if (!w) return;
            state.lastSignWord = w;
            rec.currentSignWord = w;
            broadcast(function (p) { updateSignProgress(p, info, rec.id); });
          },
          onDone: function () { /* 以 Promise 结果为准，避免重复处理 */ }
        });
        signPromise = Promise.resolve(p0).then(function (sum) { return sum; }, function (e) {
          return { ok: false, error: 'exception', message: '手语演示异常：' + errText(e) };
        });
      } catch (e) {
        signError = '手语演示异常：' + errText(e);
      }
    }

    var speakNow = null;
    if (opts.speak !== false) {
      if (!dv || typeof dv.speak !== 'function') {
        speechError = '全双工语音模块（XZDuplexVoice）未加载，未同步语音播报';
      } else {
        try {
          speakNow = Promise.resolve(dv.speak(rec.displayText)).then(function (sr) {
            if (sr && sr.ok) return { ok: true };
            return { ok: false, error: (sr && (sr.error || sr.message)) ? String(sr.error || sr.message) : '全双工语音播报失败' };
          }, function (e) {
            return { ok: false, error: '全双工语音播报异常：' + errText(e) };
          });
        } catch (e) {
          speechError = '全双工语音播报异常：' + errText(e);
        }
      }
    }

    /* 等手语演示结束 */
    if (signPromise) {
      var sum = await signPromise;
      if (sum && sum.ok) {
        rec.signPlayed = true;
        if (isArr(sum.skipped) && sum.skipped.length) {
          var merged = rec.missingWords.slice();
          for (var k = 0; k < sum.skipped.length; k++) uniquePush(merged, sum.skipped[k]);
          rec.missingWords = merged;
        }
        if (isArr(sum.unknown) && sum.unknown.length) {
          var uk = rec.unknownWords || [];
          for (var u = 0; u < sum.unknown.length; u++) uniquePush(uk, sum.unknown[u]);
          rec.unknownWords = uk;
        }
      } else {
        signError = signFailureText(sum);
        if (sum && isArr(sum.skipped) && sum.skipped.length) {
          var mm = rec.missingWords.slice();
          for (var s = 0; s < sum.skipped.length; s++) uniquePush(mm, sum.skipped[s]);
          rec.missingWords = mm;
        }
        if (sum && isArr(sum.unknown) && sum.unknown.length) {
          var uu = rec.unknownWords || [];
          for (var u2 = 0; u2 < sum.unknown.length; u2++) uniquePush(uu, sum.unknown[u2]);
          rec.unknownWords = uu;
        }
      }
    }
    if (rec.missingWords.length && !rec.missingHint) {
      rec.missingHint = '缺少 3D 动作模板的词（演示时跳过）：' + rec.missingWords.join('、');
    }

    /* 等语音播报结果 */
    if (speakNow) {
      var sr = await speakNow;
      if (sr && sr.ok) speechUsed = true;
      else speechError = (sr && sr.error) || '全双工语音播报失败';
    }
    rec.speechUsed = speechUsed;
    rec.speechError = speechError;
    rec.signError = signError;

    /* 汇总错误（如实保留所有失败/降级信息） */
    var errs = [];
    if (signError) errs.push(signError);
    if (speechError) errs.push(speechError);
    rec.error = errs.join('；');
    if (rec.modelError && !rec.modelUsed) rec.modelNote = '未用大模型：' + rec.modelError;

    appendRecord(rec);

    var out = {
      ok: rec.signPlayed,
      displayText: rec.displayText,
      signPlayed: rec.signPlayed,
      speechUsed: rec.speechUsed,
      error: rec.error || undefined,
      modelUsed: rec.modelUsed,
      modelError: rec.modelError || undefined,
      missingWords: rec.missingWords.slice(),
      missingHint: rec.missingHint || undefined,
      record: rec
    };
    broadcast(function (p) { renderPanelAfterOfficer(p, rec, out); });
    return out;
  }

  /* ================================================================== */
  /* 公开异步编排：听障者 → 办案人员                                      */
  /* ================================================================== */
  async function sendDeafToOfficer(input, opts) {
    opts = opts || {};
    var plan = buildDeafToHearingPlan(input, opts);
    var baseOut = { ok: false, displayText: plan.rawText || '', signPlayed: false, speechUsed: false, modelUsed: false };
    if (!plan.ok) {
      baseOut.error = '请输入或选择听障者的表达内容（文字或手语词序列，如：帮助 谢谢 水）';
      return baseOut;
    }
    var caseId = pickCaseId(opts);
    var inputDisplay = isArr(input) ? plan.rawText : trimText(input);
    var rec = {
      id: 'r' + (++state.seq),
      ts: Date.now(),
      direction: 'deaf_to_officer',
      inputText: inputDisplay || plan.rawText,
      rawText: plan.rawText,
      words: plan.words.slice(),
      displayText: plan.rawText,
      modelUsed: false,
      modelError: '',
      modelSummary: '',
      accessibleReply: '',
      conflictsCount: 0,
      speechUsed: false,
      speechError: '',
      error: ''
    };

    /* 1) 多模态语义融合：带 signs 手语词 + 文本，由大模型把词序整理为通顺陈述/意图 */
    var payload = {
      text: plan.rawText,
      speech: { transcript: plan.rawText, energy: 0, t0: 0, t1: 0 },
      signs: plan.signs,
      lip: [],
      faceEvents: [],
      case_id: caseId
    };
    if (opts.multimodalExtras && isObj(opts.multimodalExtras)) {
      try {
        var ex = opts.multimodalExtras;
        if (isArr(ex.lip)) payload.lip = ex.lip;
        if (isArr(ex.faceEvents)) payload.faceEvents = ex.faceEvents;
        if (isArr(ex.gestures)) payload.gestures = ex.gestures;
      } catch (e0) {}
    }
    var mm = await callMultimodal(payload);
    if (mm.ok && mm.data) {
      rec.modelUsed = true;
      var d = mm.data;
      var derived = deriveDeafDisplayText(d, plan.rawText);
      rec.displayText = derived.text || plan.rawText;
      rec.displayFrom = derived.from;
      if (typeof d.summary === 'string') rec.modelSummary = d.summary;
      if (d.accessible && typeof d.accessible === 'object' && d.accessible.reply_text) {
        rec.accessibleReply = String(d.accessible.reply_text);
      }
      if (isArr(d.conflicts)) rec.conflictsCount = d.conflicts.length;
    } else {
      rec.modelError = mm.message || '大模型多模态语义融合失败';
      rec.displayText = plan.rawText;
      rec.displayFrom = 'raw';
    }

    /* 2) 全双工实时语音“说”给办案人员（禁止 TTS；失败如实暴露） */
    var speechUsed = false;
    var speechError = '';
    var dv = (root && root.XZDuplexVoice) ? root.XZDuplexVoice : null;
    if (!dv || typeof dv.speak !== 'function') {
      speechError = '全双工语音模块（XZDuplexVoice）未加载，无法语音回复';
    } else {
      try {
        var sr = await dv.speak(rec.displayText);
        if (sr && sr.ok) speechUsed = true;
        else speechError = (sr && (sr.error || sr.message)) ? String(sr.error || sr.message) : '全双工实时语音播报失败';
      } catch (e) {
        speechError = '全双工实时语音异常：' + errText(e);
      }
    }
    rec.speechUsed = speechUsed;
    rec.speechError = speechError;

    var errs = [];
    if (!rec.modelUsed && rec.modelError) errs.push('未用大模型：' + rec.modelError);
    if (speechError) errs.push(speechError);
    rec.error = errs.join('；');
    if (rec.modelError && !rec.modelUsed) rec.modelNote = '未用大模型：' + rec.modelError;

    appendRecord(rec);

    var out = {
      ok: rec.speechUsed,
      displayText: rec.displayText,
      signPlayed: false,
      speechUsed: rec.speechUsed,
      error: rec.error || undefined,
      modelUsed: rec.modelUsed,
      modelError: rec.modelError || undefined,
      record: rec
    };
    broadcast(function (p) { renderPanelAfterDeaf(p, rec, out); });
    return out;
  }

  /* ================================================================== */
  /* 全双工会话开关                                                       */
  /* ================================================================== */
  async function startDuplex() {
    var dv = (root && root.XZDuplexVoice) ? root.XZDuplexVoice : null;
    if (!dv || typeof dv.start !== 'function') return { ok: false, error: '全双工语音模块（XZDuplexVoice）未加载，无法开启实时语音' };
    try {
      var r = await dv.start();
      if (r && r.ok) return { ok: true };
      return { ok: false, error: (r && r.error) ? String(r.error) : '全双工实时语音启动失败' };
    } catch (e) {
      return { ok: false, error: '全双工实时语音启动异常：' + errText(e) };
    }
  }
  function stopDuplex() {
    var dv = (root && root.XZDuplexVoice) ? root.XZDuplexVoice : null;
    if (!dv || typeof dv.stop !== 'function') return { ok: false, error: '全双工语音模块（XZDuplexVoice）未加载' };
    try { dv.stop(); return { ok: true }; } catch (e) { return { ok: false, error: '停止全双工会话异常：' + errText(e) }; }
  }
  function duplexIsActive() {
    try {
      var dv = (root && root.XZDuplexVoice) ? root.XZDuplexVoice : null;
      return !!(dv && typeof dv.isActive === 'function' && dv.isActive());
    } catch (e) { return false; }
  }

  /* ================================================================== */
  /* 状态探测                                                             */
  /* ================================================================== */
  function statusInfo() {
    var av = (root && root.XZSignAvatar) ? root.XZSignAvatar : null;
    var av3 = (root && root.XZAvatar) ? root.XZAvatar : null;
    var dv = (root && root.XZDuplexVoice) ? root.XZDuplexVoice : null;
    var dict = (root && root.XZSignDictionary) ? root.XZSignDictionary : null;
    var ges = (root && root.XZMultimodalGesture) ? root.XZMultimodalGesture : null;
    var avatar3dReady = false;
    if (av3 && typeof av3.isReady === 'function') { try { avatar3dReady = !!av3.isReady(); } catch (e) { avatar3dReady = false; } }
    var dictCount = 0;
    if (dict) {
      try { dictCount = typeof dict.count === 'number' ? dict.count : (typeof dict.list === 'function' ? (dict.list({ all: true }) || []).length : 0); } catch (e2) { dictCount = 0; }
    }
    var tplCount = 0;
    if (ges && typeof ges.listTemplates === 'function') { try { tplCount = (ges.listTemplates() || []).length; } catch (e3) { tplCount = 0; } }
    return {
      signAvatarLoaded: !!(av && typeof av.playText === 'function'),
      avatar3dLoaded: !!av3,
      avatar3dReady: avatar3dReady,
      duplexLoaded: !!(dv && typeof dv.speak === 'function'),
      duplexActive: duplexIsActive(),
      dictLoaded: !!dict,
      dictCount: dictCount,
      gestureLoaded: !!ges,
      gestureTemplates: tplCount
    };
  }

  /* ================================================================== */
  /* 记录管理                                                             */
  /* ================================================================== */
  function appendRecord(rec) {
    state.records.push(rec);
    if (state.records.length > 500) state.records.splice(0, state.records.length - 500);
    broadcast(function (p) { renderRecords(p); });
  }
  function getRecords() { return state.records.slice(); }
  function clearRecords() {
    state.records = [];
    state.lastSignWord = '';
    broadcast(function (p) { renderRecords(p); resetPanelOutputs(p); });
    return { ok: true };
  }
  function exportText(format, opts) {
    opts = opts || {};
    return formatSessionExport(state.records, format || 'txt', { caseId: pickCaseId(opts), now: opts.now || Date.now() });
  }
  function setCaseId(id) {
    state.caseId = String(id == null ? '' : id);
    broadcast(function (p) { refreshPanelStatus(p); });
    return state.caseId;
  }
  function getCaseId() { return pickCaseId(); }

  /* ================================================================== */
  /* DOM 面板（仅浏览器）                                                 */
  /* ================================================================== */
  function injectStyle() {
    if (state.stylesInjected) return;
    if (typeof document === 'undefined') return;
    if (document.getElementById(STYLE_ID)) { state.stylesInjected = true; return; }
    var s = document.createElement('style');
    s.id = STYLE_ID;
    s.textContent = [
      '.al-root{margin:6px 0 4px;border:1px solid rgba(20,184,166,.4);border-radius:14px;background:linear-gradient(180deg,rgba(255,255,255,.98),rgba(246,253,252,.97));padding:12px 14px;display:flex;flex-direction:column;gap:9px;color:#1b2436;font-size:12px;line-height:1.55;box-sizing:border-box}',
      '.al-root *{box-sizing:border-box}',
      '.al-head{display:flex;align-items:center;gap:8px;flex-wrap:wrap}',
      '.al-title{font-size:14px;font-weight:700}',
      '.al-sub{font-size:10.5px;color:#7a879f}',
      '.al-tools{margin-left:auto;display:flex;gap:6px;flex-wrap:wrap}',
      '.al-btn{height:28px;font-size:11px;padding:0 10px;border-radius:8px;border:1px solid rgba(23,38,74,.12);background:#fff;color:#1b2436;cursor:pointer;font-family:inherit;white-space:nowrap}',
      '.al-btn:hover{border-color:rgba(20,184,166,.65);color:#0f766e;background:rgba(20,184,166,.07)}',
      '.al-btn:disabled{opacity:.55;cursor:not-allowed}',
      '.al-btn.primary{background:linear-gradient(120deg,#0d9488,#14b8a6);border-color:transparent;color:#fff;font-weight:700}',
      '.al-btn.warn{background:linear-gradient(120deg,#d97706,#f59e0b);border-color:transparent;color:#fff;font-weight:700}',
      '.al-btn.mini{height:23px;font-size:10px;padding:0 7px;border-radius:6px}',
      '.al-statusrow{display:flex;gap:6px;flex-wrap:wrap;align-items:center}',
      '.al-chip{font-size:10px;font-weight:700;padding:1px 8px;border-radius:9px;border:1px solid rgba(23,38,74,.12);background:rgba(23,38,74,.04);color:#51607a;white-space:nowrap}',
      '.al-chip.ok{background:rgba(16,185,129,.12);border-color:rgba(16,185,129,.4);color:#0f766e}',
      '.al-chip.warn{background:rgba(245,158,11,.14);border-color:rgba(245,158,11,.45);color:#8a6415}',
      '.al-chip.err{background:rgba(248,113,113,.14);border-color:rgba(248,113,113,.45);color:#a32857}',
      '.al-hint{font-size:10px;color:#7a879f;line-height:1.5}',
      '.al-grid{display:grid;grid-template-columns:repeat(2,minmax(0,1fr));gap:9px}',
      '.al-sec{border:1px solid rgba(23,38,74,.09);border-radius:11px;background:#fff;padding:9px 11px;display:flex;flex-direction:column;gap:6px;min-width:0}',
      '.al-sec-h{display:flex;align-items:center;gap:6px;flex-wrap:wrap}',
      '.al-sec-h b{font-size:12.5px}',
      '.al-sec-tag{font-size:9.5px;font-weight:700;padding:1px 6px;border-radius:6px;background:rgba(20,184,166,.1);border:1px solid rgba(20,184,166,.3);color:#0f766e;white-space:nowrap}',
      '.al-sec-tag.deaf{background:rgba(245,158,11,.12);border-color:rgba(245,158,11,.38);color:#8a6415}',
      '.al-input{width:100%;min-height:58px;resize:vertical;border:1px solid rgba(23,38,74,.16);border-radius:9px;background:#fff;color:#1b2436;font-family:inherit;font-size:12px;line-height:1.6;padding:7px 9px;outline:none}',
      '.al-input:focus{border-color:rgba(20,184,166,.7);box-shadow:0 0 0 2px rgba(20,184,166,.12)}',
      '.al-actions{display:flex;align-items:center;gap:6px;flex-wrap:wrap}',
      '.al-select{height:26px;font-size:11px;border-radius:7px;border:1px solid rgba(23,38,74,.14);background:#fff;color:#1b2436;font-family:inherit;max-width:190px}',
      '.al-big{font-size:19px;font-weight:800;line-height:1.45;color:#0f3d3a;background:linear-gradient(120deg,rgba(20,184,166,.12),rgba(14,116,144,.06));border:1px solid rgba(20,184,166,.35);border-radius:10px;padding:8px 11px;min-height:44px;word-break:break-word}',
      '.al-big.deaf{background:linear-gradient(120deg,rgba(245,158,11,.12),rgba(217,119,6,.05));border-color:rgba(245,158,11,.4);color:#5b3a05}',
      '.al-signword{font-size:11px;color:#0f766e;font-weight:700;min-height:16px}',
      '.al-miss{font-size:10.5px;color:#8a6415;background:rgba(245,158,11,.13);border:1px solid rgba(245,158,11,.35);border-radius:7px;padding:3px 7px;word-break:break-word}',
      '.al-msg{font-size:10.5px;color:#4a5670;white-space:pre-wrap;word-break:break-word}',
      '.al-msg.err{color:#a32857}.al-msg.ok{color:#0f766e}',
      '.al-records{border:1px solid rgba(23,38,74,.09);border-radius:11px;background:#fff;padding:9px 11px;display:flex;flex-direction:column;gap:7px;max-height:340px;overflow:auto}',
      '.al-records-h{display:flex;align-items:center;gap:6px;flex-wrap:wrap;position:sticky;top:0;background:#fff;padding-bottom:2px;z-index:1}',
      '.al-records-h b{font-size:12.5px}',
      '.al-records-tools{margin-left:auto;display:flex;gap:5px;flex-wrap:wrap}',
      '.al-bubble{border:1px solid rgba(23,38,74,.09);border-left:3px solid #94a3b8;border-radius:10px;background:#fff;padding:7px 9px;display:flex;flex-direction:column;gap:3px}',
      '.al-bubble.officer{border-left-color:#14b8a6;background:rgba(20,184,166,.03)}',
      '.al-bubble.deaf{border-left-color:#f59e0b;background:rgba(245,158,11,.035)}',
      '.al-bubble-h{display:flex;align-items:center;gap:6px;flex-wrap:wrap}',
      '.al-bubble-dir{font-size:11px;font-weight:700}',
      '.al-bubble-time{font-size:9.5px;color:#8b96ab;font-family:Consolas,Menlo,monospace}',
      '.al-bubble-tags{margin-left:auto;display:flex;gap:4px;flex-wrap:wrap}',
      '.al-tag{font-size:9.5px;padding:1px 6px;border-radius:6px;background:rgba(23,38,74,.05);border:1px solid rgba(23,38,74,.1);color:#51607a;white-space:nowrap}',
      '.al-tag.model{background:rgba(56,189,248,.1);border-color:rgba(56,189,248,.32);color:#0b6a8a}',
      '.al-tag.sign{background:rgba(20,184,166,.1);border-color:rgba(20,184,166,.34);color:#0f766e}',
      '.al-tag.speech{background:rgba(47,107,255,.09);border-color:rgba(47,107,255,.3);color:#2453c7}',
      '.al-tag.bad{background:rgba(248,113,113,.12);border-color:rgba(248,113,113,.4);color:#a32857}',
      '.al-bubble-text{font-size:12px;font-weight:700;color:#1b2436;word-break:break-word;white-space:pre-wrap}',
      '.al-bubble-raw{font-size:10.5px;color:#51607a;word-break:break-word;white-space:pre-wrap}',
      '.al-bubble-meta{font-size:10px;color:#7a879f;word-break:break-word;white-space:pre-wrap}',
      '.al-bubble-err{font-size:10.5px;color:#a32857;word-break:break-word;white-space:pre-wrap}',
      '.al-empty{font-size:11px;color:#8b96ab;padding:4px 2px}',
      '@media(max-width:760px){.al-grid{grid-template-columns:1fr}}'
    ].join('\n');
    (document.head || document.documentElement).appendChild(s);
    state.stylesInjected = true;
  }

  function el(tag, cls, text) {
    var e = document.createElement(tag);
    if (cls) e.className = cls;
    if (text != null) e.textContent = String(text);
    return e;
  }
  function clearNode(n) { while (n && n.firstChild) n.removeChild(n.firstChild); }
  function broadcast(fn) {
    for (var i = 0; i < state.panels.length; i++) {
      try { fn(state.panels[i]); } catch (e) {}
    }
  }

  function refreshPanelStatus(p) {
    if (!p || !p.els) return;
    var st = statusInfo();
    var els = p.els;
    /* 数字人状态 */
    if (st.signAvatarLoaded) {
      if (st.avatar3dReady) { setChip(els.cAvatar, '3D 数字人：已就绪', 'ok'); }
      else if (st.avatar3dLoaded) { setChip(els.cAvatar, '3D 数字人：未就绪（XZAvatar.isReady=false）', 'warn'); }
      else { setChip(els.cAvatar, '3D 数字人：XZAvatar 未加载（手语演示会提示）', 'warn'); }
    } else {
      setChip(els.cAvatar, '3D 手语模块：未加载（XZSignAvatar）', 'err');
    }
    /* 全双工状态 */
    if (st.duplexLoaded) {
      if (st.duplexActive) setChip(els.cDuplex, '全双工实时语音：进行中', 'ok');
      else setChip(els.cDuplex, '全双工实时语音：待命（豆包端到端，非 TTS）', '');
    } else {
      setChip(els.cDuplex, '全双工语音：未加载（XZDuplexVoice）', 'err');
    }
    /* 词典状态 */
    if (st.dictLoaded) setChip(els.cDict, '手语词典：' + (st.dictCount || '已加载') + ' 词', 'ok');
    else setChip(els.cDict, '手语词典：未加载（XZSignDictionary）', 'warn');
    /* 手势识别（可选） */
    if (st.gestureLoaded) setChip(els.cGesture, '手势识别/校准：已加载（模板 ' + st.gestureTemplates + ' 个）', 'ok');
    else setChip(els.cGesture, '手势识别/校准：未加载（可选）', '');
    /* 全双工按钮文案 */
    if (els.btnDuplex) els.btnDuplex.textContent = st.duplexActive ? '停止全双工监听' : '开始全双工语音';
    populateTemplateSelect(p);
  }

  function setChip(e, text, cls) {
    if (!e) return;
    e.textContent = String(text);
    e.className = 'al-chip' + (cls ? (' ' + cls) : '');
  }

  function populateTemplateSelect(p) {
    if (!p || !p.els || !p.els.tplSelect) return;
    var sel = p.els.tplSelect;
    var ges = (root && root.XZMultimodalGesture) ? root.XZMultimodalGesture : null;
    var tpls = [];
    if (ges && typeof ges.listTemplates === 'function') {
      try { tpls = ges.listTemplates() || []; } catch (e) { tpls = []; }
    }
    var sig = tpls.length ? tpls.map(function (t) { return String(t.word || t.name || ''); }).join('|') : '';
    if (sel.getAttribute('data-sig') === sig) return;
    sel.setAttribute('data-sig', sig);
    clearNode(sel);
    var opt0 = el('option', '', tpls.length ? ('已识别模板绑定的手语词（' + tpls.length + '）') : '识别模板绑定的手语词（暂无）');
    opt0.value = '';
    sel.appendChild(opt0);
    for (var i = 0; i < tpls.length; i++) {
      var w = String(tpls[i].word || tpls[i].name || '').trim();
      if (!w) continue;
      var o = el('option', '', w);
      o.value = w;
      sel.appendChild(o);
    }
    sel.disabled = !tpls.length;
  }

  function renderRecords(p) {
    if (!p || !p.els) return;
    var box = p.els.records;
    clearNode(box);
    if (!state.records.length) {
      box.appendChild(el('div', 'al-empty', '暂无对话记录。上方任一侧发送后会自动记录（方向、时间、大模型整理、手语缺失词、语音与错误）。'));
      return;
    }
    for (var i = 0; i < state.records.length; i++) {
      box.appendChild(buildBubble(state.records[i]));
    }
    try { box.scrollTop = box.scrollHeight; } catch (e) {}
  }

  function buildBubble(r) {
    r = r || {};
    var isOfficer = r.direction !== 'deaf_to_officer';
    var b = el('div', 'al-bubble ' + (isOfficer ? 'officer' : 'deaf'));
    var h = el('div', 'al-bubble-h');
    h.appendChild(el('span', 'al-bubble-dir', DIR_LABEL[r.direction] || '记录'));
    h.appendChild(el('span', 'al-bubble-time', fmtTime(r.ts)));
    var tags = el('div', 'al-bubble-tags');
    tags.appendChild(el('span', 'al-tag', isOfficer ? '文本输入' : (isArr(r.words) && r.words.length ? '手语词/文字' : '文字')));
    if (r.modelUsed) tags.appendChild(el('span', 'al-tag model', '大模型已整理'));
    else if (r.modelError) tags.appendChild(el('span', 'al-tag bad', '未用大模型'));
    if (isOfficer) {
      tags.appendChild(el('span', 'al-tag ' + (r.signPlayed ? 'sign' : 'bad'), r.signPlayed ? '手语已演示' : '手语未演示'));
    }
    tags.appendChild(el('span', 'al-tag ' + (r.speechUsed ? 'speech' : 'bad'), r.speechUsed ? '全双工语音已播报' : '全双工语音未播报'));
    h.appendChild(tags);
    b.appendChild(h);

    if (!isOfficer && isArr(r.words) && r.words.length) {
      b.appendChild(el('div', 'al-bubble-raw', '手语词序列：' + r.words.join(' ')));
    } else {
      b.appendChild(el('div', 'al-bubble-raw', '原文：' + String(r.inputText == null ? '' : r.inputText)));
    }
    b.appendChild(el('div', 'al-bubble-text', '展示/回复文本：' + String(r.displayText == null ? '' : r.displayText)));

    var meta = [];
    if (r.modelUsed) {
      meta.push('大模型语义整理：已使用' + (r.intentLabel ? ('（意图：' + r.intentLabel + '）') : '') + (r.modelSource ? (' · 来源：' + r.modelSource) : ''));
    } else if (r.modelError) {
      meta.push('未用大模型：' + r.modelError);
    }
    if (r.modelSummary) meta.push('模型说明：' + clip(r.modelSummary, 120));
    if (isArr(r.clarifications) && r.clarifications.length) meta.push('需澄清：' + r.clarifications.join('；'));
    if (isOfficer) {
      if (r.signPlayed) {
        meta.push('手语演示：已演示' + (isArr(r.missingWords) && r.missingWords.length ? ('（跳过缺失词：' + r.missingWords.join('、') + '）') : ''));
      } else if (r.signError) {
        meta.push('手语演示失败：' + r.signError);
      }
    }
    if (!isOfficer && r.accessibleReply) meta.push('无障碍应答建议（仅辅助，需人工核实）：' + clip(r.accessibleReply, 120));
    if (r.speechUsed) meta.push('全双工语音：已播报（豆包端到端实时语音，非 TTS）');
    else if (r.speechError) meta.push('全双工语音：未播报（' + r.speechError + '）');
    if (meta.length) b.appendChild(el('div', 'al-bubble-meta', meta.join('\n')));
    if (r.error) b.appendChild(el('div', 'al-bubble-err', '错误/降级：' + r.error));
    return b;
  }

  function resetPanelOutputs(p) {
    if (!p || !p.els) return;
    if (p.els.signBig) p.els.signBig.textContent = '等待办案人员发送文本 → 在此显示大字字幕';
    if (p.els.signWord) p.els.signWord.textContent = '';
    if (p.els.missHint) { p.els.missHint.textContent = ''; p.els.missHint.style.display = 'none'; }
    if (p.els.deafBig) p.els.deafBig.textContent = '等待听障者表达 → 在此显示大模型整理后的大字文本';
    if (p.els.officerMsg) p.els.officerMsg.textContent = '';
    if (p.els.deafMsg) p.els.deafMsg.textContent = '';
  }

  function updateSignProgress(p, info, recId) {
    if (!p || !p.els || !info) return;
    var w = info.word ? String(info.word) : '';
    var idx = info.index || info.position || 0;
    var total = info.total || 0;
    p.els.signWord.textContent = w ? ('当前手语词：' + w + (total ? ('（' + idx + '/' + total + '）') : '') + (info.desc ? (' · ' + info.desc) : '')) : '';
  }

  function renderPanelAfterOfficer(p, rec, out) {
    if (!p || !p.els) return;
    var els = p.els;
    els.signBig.textContent = rec.displayText || '';
    els.signWord.textContent = '';
    var missTxt = '';
    if (rec.missingWords && rec.missingWords.length) missTxt = '缺少 3D 动作模板的词（演示时跳过）：' + rec.missingWords.join('、');
    else if (rec.missingHint) missTxt = rec.missingHint;
    els.missHint.textContent = missTxt;
    els.missHint.style.display = missTxt ? '' : 'none';
    var parts = [];
    if (rec.modelUsed) parts.push('已用大模型语义整理' + (rec.intentLabel ? ('（意图：' + rec.intentLabel + '）') : '') + '。');
    else if (rec.modelError) parts.push('未用大模型：' + rec.modelError);
    if (rec.signPlayed) parts.push('手语演示完成。');
    else if (rec.signError) parts.push('手语演示失败：' + rec.signError);
    if (rec.speechUsed) parts.push('全双工语音已同步播报。');
    else if (rec.speechError) parts.push('语音未播报：' + rec.speechError);
    els.officerMsg.textContent = parts.join(' ');
    els.officerMsg.className = 'al-msg ' + (out.ok ? 'ok' : 'err');
    refreshPanelStatus(p);
  }

  function renderPanelAfterDeaf(p, rec, out) {
    if (!p || !p.els) return;
    var els = p.els;
    els.deafBig.textContent = rec.displayText || '';
    var parts = [];
    if (rec.modelUsed) parts.push('已用大模型多模态整理' + (rec.displayFrom === 'raw' ? '（未取得语义条目，保持词序原文）' : '为通顺陈述。'));
    else if (rec.modelError) parts.push('未用大模型：' + rec.modelError + '（已回退原文并如实标注）');
    if (rec.speechUsed) parts.push('全双工实时语音已播报。');
    else if (rec.speechError) parts.push('语音播报失败：' + rec.speechError);
    els.deafMsg.textContent = parts.join(' ');
    els.deafMsg.className = 'al-msg ' + (out.ok ? 'ok' : 'err');
    refreshPanelStatus(p);
  }

  function downloadText(filename, text) {
    try {
      var blob = new Blob([text], { type: 'text/plain;charset=utf-8' });
      var url = URL.createObjectURL(blob);
      var a = document.createElement('a');
      a.href = url;
      a.download = filename;
      a.style.display = 'none';
      (document.body || document.documentElement).appendChild(a);
      a.click();
      setTimeout(function () {
        try { a.parentNode && a.parentNode.removeChild(a); URL.revokeObjectURL(url); } catch (e) {}
      }, 400);
      return { ok: true, filename: filename };
    } catch (e) {
      return { ok: false, error: '下载失败：' + errText(e) };
    }
  }

  function copyText(text, p, statusEl) {
    function done(ok, msg) {
      if (statusEl) { statusEl.textContent = msg; statusEl.className = 'al-msg ' + (ok ? 'ok' : 'err'); }
    }
    try {
      if (typeof navigator !== 'undefined' && navigator.clipboard && typeof navigator.clipboard.writeText === 'function') {
        navigator.clipboard.writeText(text).then(function () { done(true, '已复制到剪贴板（' + text.split('\n').length + ' 行）'); },
          function () { fallbackCopy(); });
        return;
      }
    } catch (e) {}
    fallbackCopy();
    function fallbackCopy() {
      try {
        var ta = document.createElement('textarea');
        ta.value = text;
        ta.style.position = 'fixed';
        ta.style.left = '-9999px';
        (document.body || document.documentElement).appendChild(ta);
        ta.select();
        var ok = document.execCommand && document.execCommand('copy');
        if (ta.parentNode) ta.parentNode.removeChild(ta);
        done(!!ok, ok ? '已复制到剪贴板' : '复制失败：浏览器不支持剪贴板写入，请使用「下载 .txt」');
      } catch (e2) {
        done(false, '复制失败：' + errText(e2) + '，请使用「下载 .txt」');
      }
    }
  }

  function buildPanel(box, opts) {
    injectStyle();
    var p = { box: box, els: {}, disposed: false };
    var rootEl = el('div', 'al-root');

    /* 标题栏 */
    var head = el('div', 'al-head');
    head.appendChild(el('div', 'al-title', '无障碍双向询问 · 手语 · 全双工实时语音 · 3D 数字人'));
    head.appendChild(el('div', 'al-sub', '聋哑/听障人士 ↔ 办案人员 · 手语演示与语义整理仅作辅助'));
    var tools = el('div', 'al-tools');
    var btnRefresh = el('button', 'al-btn', '刷新状态');
    btnRefresh.type = 'button';
    var btnDuplex = el('button', 'al-btn primary', '开始全双工语音');
    btnDuplex.type = 'button';
    tools.appendChild(btnRefresh);
    tools.appendChild(btnDuplex);
    head.appendChild(tools);
    rootEl.appendChild(head);

    /* 状态行 */
    var statusRow = el('div', 'al-statusrow');
    var cAvatar = el('span', 'al-chip', '3D 数字人：检测中…');
    var cDuplex = el('span', 'al-chip', '全双工实时语音：检测中…');
    var cDict = el('span', 'al-chip', '手语词典：检测中…');
    var cGesture = el('span', 'al-chip', '手势识别/校准：检测中…');
    statusRow.appendChild(cAvatar); statusRow.appendChild(cDuplex); statusRow.appendChild(cDict); statusRow.appendChild(cGesture);
    rootEl.appendChild(statusRow);
    rootEl.appendChild(el('div', 'al-hint',
      '说明：全双工为豆包 Seeduplex 端到端实时语音（模型实时语音回复，不走系统语音合成/TTS）；3D 数字人手语为通用手语词形示意动画（' + SIGN_DICT_NOTE + '）。' +
      '「开始全双工语音」会请求麦克风，用于办案人员直接语音提问；若不开启，可在下方文字输入后发送。'));
    var ms = el('div', 'al-msg', '');
    ms.textContent = '';
    rootEl.appendChild(ms);

    /* 两栏对话区 */
    var grid = el('div', 'al-grid');

    /* 左：办案人员 → 听障者 */
    var secO = el('div', 'al-sec');
    var hO = el('div', 'al-sec-h');
    hO.appendChild(el('b', '', '办案人员 → 听障者'));
    hO.appendChild(el('span', 'al-sec-tag', '语义整理 → 手语演示 → 语音同步'));
    secO.appendChild(hO);
    secO.appendChild(el('div', 'al-hint', '输入要传达给听障者的文本，先经大模型语义整理（失败用原文并标注），再在 3D 数字人上逐词演示手语并同步全双工语音读出。'));
    var officerInput = el('textarea', 'al-input');
    officerInput.placeholder = '例如：谢谢，请出示证件。';
    officerInput.value = '';
    secO.appendChild(officerInput);
    var actO = el('div', 'al-actions');
    var btnOfficer = el('button', 'al-btn primary', '发送 → 手语演示');
    btnOfficer.type = 'button';
    var btnOfficerStop = el('button', 'al-btn mini', '停止手语演示');
    btnOfficerStop.type = 'button';
    actO.appendChild(btnOfficer); actO.appendChild(btnOfficerStop);
    secO.appendChild(actO);
    var officerMsg = el('div', 'al-msg', '');
    secO.appendChild(officerMsg);
    var signBig = el('div', 'al-big', '等待办案人员发送文本 → 在此显示大字字幕');
    secO.appendChild(signBig);
    var signWord = el('div', 'al-signword', '');
    secO.appendChild(signWord);
    var missHint = el('div', 'al-miss', '');
    missHint.style.display = 'none';
    secO.appendChild(missHint);
    grid.appendChild(secO);

    /* 右：听障者 → 办案人员 */
    var secD = el('div', 'al-sec');
    var hD = el('div', 'al-sec-h');
    hD.appendChild(el('b', '', '听障者 → 办案人员'));
    hD.appendChild(el('span', 'al-sec-tag deaf', '手语词/文字 → 语义融合 → 全双工语音'));
    secD.appendChild(hD);
    secD.appendChild(el('div', 'al-hint', '输入文字，或手语词序列（如：手语词：帮助 谢谢 水），可由大模型整理为通顺陈述，再用全双工实时语音“说”给办案人员（不使用 TTS）。'));
    var deafInput = el('textarea', 'al-input');
    deafInput.placeholder = '手势/手语词序列或文字，例如：帮助 谢谢 水';
    deafInput.value = '';
    secD.appendChild(deafInput);
    var actD = el('div', 'al-actions');
    var tplSelect = el('select', 'al-select', '');
    var btnTplFill = el('button', 'al-btn mini', '填入已校准词');
    btnTplFill.type = 'button';
    var btnDeaf = el('button', 'al-btn warn', '发送 → 语音回复');
    btnDeaf.type = 'button';
    actD.appendChild(tplSelect); actD.appendChild(btnTplFill); actD.appendChild(btnDeaf);
    secD.appendChild(actD);
    var deafMsg = el('div', 'al-msg', '');
    secD.appendChild(deafMsg);
    var deafBig = el('div', 'al-big deaf', '等待听障者表达 → 在此显示大模型整理后的大字文本');
    secD.appendChild(deafBig);
    grid.appendChild(secD);

    rootEl.appendChild(grid);

    /* 对话记录区 */
    var recWrap = el('div', 'al-records');
    var recHead = el('div', 'al-records-h');
    recHead.appendChild(el('b', '', '对话记录'));
    var recTools = el('div', 'al-records-tools');
    var btnClear = el('button', 'al-btn mini', '清空记录');
    btnClear.type = 'button';
    var btnCopy = el('button', 'al-btn mini', '复制文本');
    btnCopy.type = 'button';
    var btnTxt = el('button', 'al-btn mini', '下载 .txt');
    btnTxt.type = 'button';
    var btnMd = el('button', 'al-btn mini', '下载 .md');
    btnMd.type = 'button';
    recTools.appendChild(btnClear); recTools.appendChild(btnCopy); recTools.appendChild(btnTxt); recTools.appendChild(btnMd);
    recHead.appendChild(recTools);
    recWrap.appendChild(recHead);
    var recordsBox = el('div', '', '');
    recWrap.appendChild(recordsBox);
    rootEl.appendChild(recWrap);

    p.els = {
      root: rootEl, cAvatar: cAvatar, cDuplex: cDuplex, cDict: cDict, cGesture: cGesture,
      btnDuplex: btnDuplex, btnRefresh: btnRefresh,
      officerInput: officerInput, btnOfficer: btnOfficer, btnOfficerStop: btnOfficerStop,
      officerMsg: officerMsg, signBig: signBig, signWord: signWord, missHint: missHint,
      deafInput: deafInput, tplSelect: tplSelect, btnTplFill: btnTplFill, btnDeaf: btnDeaf,
      deafMsg: deafMsg, deafBig: deafBig,
      records: recordsBox, msg: ms,
      btnClear: btnClear, btnCopy: btnCopy, btnTxt: btnTxt, btnMd: btnMd
    };

    /* 事件绑定 */
    var busyOfficer = false, busyDeaf = false;
    btnRefresh.onclick = function () { refreshPanelStatus(p); };
    btnDuplex.onclick = async function () {
      btnDuplex.disabled = true;
      try {
        if (duplexIsActive()) {
          var sr = stopDuplex();
          ms.textContent = sr.ok ? '已停止全双工实时语音会话。' : ('停止失败：' + sr.error);
          ms.className = 'al-msg ' + (sr.ok ? 'ok' : 'err');
        } else {
          ms.textContent = '正在开启全双工实时语音（将请求麦克风，请允许）…';
          ms.className = 'al-msg';
          var r = await startDuplex();
          if (r.ok) { ms.textContent = '全双工实时语音已开启：办案人员可直接语音说话（豆包端到端实时语音，非 TTS）。'; ms.className = 'al-msg ok'; }
          else { ms.textContent = '全双工开启失败：' + (r.error || '未知错误'); ms.className = 'al-msg err'; }
        }
      } finally {
        btnDuplex.disabled = false;
        refreshPanelStatus(p);
      }
    };
    btnOfficer.onclick = async function () {
      if (busyOfficer) return;
      var txt = officerInput.value || '';
      if (!trimText(txt)) { officerMsg.textContent = '请先输入要发送给听障者的文本。'; officerMsg.className = 'al-msg err'; try { officerInput.focus(); } catch (e) {} return; }
      busyOfficer = true; btnOfficer.disabled = true; btnOfficer.textContent = '处理中…';
      officerMsg.textContent = '正在语义整理并演示手语…'; officerMsg.className = 'al-msg';
      try {
        var r = await sendOfficerToDeaf(txt);
        if (!r.ok && r.error) {
          /* 详细消息已在 renderPanelAfterOfficer 填充 */
        }
      } finally {
        busyOfficer = false; btnOfficer.disabled = false; btnOfficer.textContent = '发送 → 手语演示';
      }
    };
    btnOfficerStop.onclick = function () {
      var av = (root && root.XZSignAvatar) ? root.XZSignAvatar : null;
      if (!av || typeof av.stop !== 'function') { officerMsg.textContent = '手语演示模块未加载，无演示可停止。'; officerMsg.className = 'al-msg err'; return; }
      try { av.stop(); officerMsg.textContent = '已请求停止手语演示。'; officerMsg.className = 'al-msg'; } catch (e) { officerMsg.textContent = '停止失败：' + errText(e); officerMsg.className = 'al-msg err'; }
    };
    btnTplFill.onclick = function () {
      var w = tplSelect && tplSelect.value ? String(tplSelect.value) : '';
      if (!w) { deafMsg.textContent = '暂无可填入的识别模板绑定手语词（需先在「手势/动作/手语识别」处手势模板校准）。'; deafMsg.className = 'al-msg err'; return; }
      var cur = trimText(deafInput.value);
      deafInput.value = cur ? (cur + ' ' + w) : w;
      deafMsg.textContent = '已填入手语词：' + w; deafMsg.className = 'al-msg ok';
    };
    btnDeaf.onclick = async function () {
      if (busyDeaf) return;
      var txt = deafInput.value || '';
      if (!trimText(txt)) { deafMsg.textContent = '请先输入文字或手语词序列（如：帮助 谢谢 水）。'; deafMsg.className = 'al-msg err'; try { deafInput.focus(); } catch (e) {} return; }
      busyDeaf = true; btnDeaf.disabled = true; btnDeaf.textContent = '处理中…';
      deafMsg.textContent = '正在大模型多模态整理并用全双工语音回复…'; deafMsg.className = 'al-msg';
      try {
        await sendDeafToOfficer(txt);
      } finally {
        busyDeaf = false; btnDeaf.disabled = false; btnDeaf.textContent = '发送 → 语音回复';
      }
    };
    btnClear.onclick = function () {
      clearRecords();
      ms.textContent = '已清空对话记录。'; ms.className = 'al-msg';
    };
    btnCopy.onclick = function () {
      copyText(exportText('txt'), p, ms);
    };
    btnTxt.onclick = function () {
      var res = downloadText('无障碍询问记录_' + stampForFile() + '.txt', exportText('txt'));
      ms.textContent = res.ok ? ('已生成下载：' + res.filename) : res.error;
      ms.className = 'al-msg ' + (res.ok ? 'ok' : 'err');
    };
    btnMd.onclick = function () {
      var res = downloadText('无障碍询问记录_' + stampForFile() + '.md', exportText('md'));
      ms.textContent = res.ok ? ('已生成下载：' + res.filename) : res.error;
      ms.className = 'al-msg ' + (res.ok ? 'ok' : 'err');
    };

    /* 记录滚动区里固定表头：把记录框内的内容容器作为 records 区 */
    p.els.records = recordsBox;

    box.appendChild(rootEl);
    state.panels.push(p);
    refreshPanelStatus(p);
    renderRecords(p);
    resetPanelOutputs(p);
    return p;
  }

  function stampForFile() {
    var d = new Date();
    return d.getFullYear() + pad2(d.getMonth() + 1) + pad2(d.getDate()) + '_' + pad2(d.getHours()) + pad2(d.getMinutes()) + pad2(d.getSeconds());
  }

  /* 面板挂载（幂等）：attach(box, opts) → 返回 panel 对象（含 els） */
  function attach(box, opts) {
    opts = opts || {};
    if (!box) return null;
    if (typeof document === 'undefined') return null;
    if (opts.caseId != null && String(opts.caseId)) state.caseId = String(opts.caseId);
    if (box.__xzAccessibilityLoopPanel) {
      refreshPanelStatus(box.__xzAccessibilityLoopPanel);
      renderRecords(box.__xzAccessibilityLoopPanel);
      return box.__xzAccessibilityLoopPanel;
    }
    var p = buildPanel(box, opts);
    box.__xzAccessibilityLoopPanel = p;
    if (opts.caseId == null) {
      try {
        var attr = box.getAttribute && box.getAttribute('data-case-id');
        if (attr && !state.caseId) state.caseId = String(attr);
      } catch (e) {}
    }
    return p;
  }

  function detach(box) {
    if (!box) return;
    var p = box.__xzAccessibilityLoopPanel;
    if (!p) return;
    p.disposed = true;
    var k = state.panels.indexOf(p);
    if (k >= 0) state.panels.splice(k, 1);
    try { if (p.els && p.els.root && p.els.root.parentNode) p.els.root.parentNode.removeChild(p.els.root); } catch (e) {}
    try { delete box.__xzAccessibilityLoopPanel; } catch (e2) { box.__xzAccessibilityLoopPanel = null; }
  }

  /* ================================================================== */
  /* 导出                                                                */
  /* ================================================================== */
  var api = {
    version: VERSION,
    /* 面板与状态 */
    attach: attach,
    detach: detach,
    setCaseId: setCaseId,
    getCaseId: getCaseId,
    refresh: function () { broadcast(function (p) { refreshPanelStatus(p); }); return statusInfo(); },
    status: statusInfo,
    isAttached: function () { return state.panels.length > 0; },
    /* 双向编排（公开异步方法） */
    sendOfficerToDeaf: sendOfficerToDeaf,
    sendDeafToOfficer: sendDeafToOfficer,
    /* 全双工会话开关 */
    startDuplex: startDuplex,
    stopDuplex: stopDuplex,
    /* 记录与导出 */
    getRecords: getRecords,
    clearRecords: clearRecords,
    exportText: exportText,
    /* 纯逻辑（供 Node 自测与其它脚本复用，不依赖 DOM/网络） */
    _core: {
      composeNluContext: composeNluContext,
      splitSignTokens: splitSignTokens,
      normalizeNluText: normalizeNluText,
      parseDictMissing: parseDictMissing,
      buildOfficerToDeafPlan: buildOfficerToDeafPlan,
      buildDeafToHearingPlan: buildDeafToHearingPlan,
      deriveDeafDisplayText: deriveDeafDisplayText,
      summarizeSession: summarizeSession,
      formatSessionExport: formatSessionExport,
      signFailureText: signFailureText
    },
    _state: state
  };
  return api;
});
