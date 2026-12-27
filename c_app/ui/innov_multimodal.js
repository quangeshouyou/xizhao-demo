/* innov_multimodal.js - 犀照「多模态语义融合中心」前端面板（双端同源）
 * 挂载：案件详情「智能研判」Tab → window.XzMultimodal.attachCaseDetail(box, caseId)
 * 后端接口：POST /multimodal/understand（基址 window.__xzApiBase || 'http://127.0.0.1:8766'）
 * 说明：语义层由大模型完成（需先配置大模型）；程序只做时间线与结构整理。
 * 输入：文字陈述 + 语音转写 + 手语词/唇语词/表情线索（每行 词|置信度|时间）+ 高级 JSON 区
 * 输出：模态徽章、统一时间线、大模型语义归类、跨模态冲突（红卡）、关键词/实体、笔记、
 *       无障碍应答建议、中文摘要与「需人工复核」提示。结果仅辅助，不构成事实/情绪/真伪结论。
 * 说明：若页面存在 window.XZMultimodalGesture / window.XZMultimodalFace 本地模块，
 *       仅展示「已检测到本地手势/表情模块（可接入）」，不强依赖、不修改它们。
 */
(function () {
  'use strict';
  if (window.XzMultimodal && window.XzMultimodal.attachCaseDetail) return;
  var STYLE_ID = 'xzMultimodalStyle';
  var injected = false;

  var MODALITY_LABEL = { text: '文本', speech: '语音', gesture: '手势', sign: '手语', lip: '唇语', face: '表情' };
  var KIND_LABEL = { emergency: '紧急求助', command: '指令', assistive: '无障碍表达', utterance: '陈述', note: '辅助线索' };
  var CONFLICT_LABEL = {
    affirm_deny_mismatch: '肯定/否定矛盾',
    speech_sign_mismatch: '语音与手语不一致',
    speech_lip_mismatch: '语音与唇语不一致',
    silent_but_speech: '静音却有语音转写',
    other: '其他冲突'
  };
  var SEV_LABEL = { critical: '严重', high: '高', medium: '中', low: '低' };

  function injectStyle() {
    if (injected) return;
    if (document.getElementById(STYLE_ID)) { injected = true; return; }
    var s = document.createElement('style');
    s.id = STYLE_ID;
    s.textContent = [
      '.mm-root{margin:6px 0 4px;border:1px solid rgba(56,189,248,.35);border-radius:14px;background:linear-gradient(180deg,rgba(255,255,255,.98),rgba(247,250,253,.97));padding:12px 14px;display:flex;flex-direction:column;gap:9px;color:#1b2436;font-size:12px;line-height:1.55;box-sizing:border-box}',
      '.mm-root *{box-sizing:border-box}',
      '.mm-head{display:flex;align-items:center;gap:8px;flex-wrap:wrap}',
      '.mm-title{font-size:14px;font-weight:700}',
      '.mm-sub{font-size:10.5px;color:#7a879f}',
      '.mm-tools{margin-left:auto;display:flex;gap:6px;flex-wrap:wrap}',
      '.mm-btn{height:28px;font-size:11px;padding:0 10px;border-radius:8px;border:1px solid rgba(23,38,74,.12);background:#fff;color:#1b2436;cursor:pointer;font-family:inherit;white-space:nowrap}',
      '.mm-btn:hover{border-color:rgba(56,189,248,.6);color:#0b6a8a;background:rgba(56,189,248,.06)}',
      '.mm-btn:disabled{opacity:.55;cursor:not-allowed}',
      '.mm-btn.primary{background:linear-gradient(120deg,#0ea5e9,#38bdf8);border-color:transparent;color:#fff;font-weight:700}',
      '.mm-btn.mini{height:23px;font-size:10px;padding:0 7px;border-radius:6px}',
      '.mm-sec{border:1px solid rgba(23,38,74,.08);border-radius:11px;background:#fff;padding:9px 11px;display:flex;flex-direction:column;gap:6px}',
      '.mm-sec-h{display:flex;align-items:center;gap:6px;flex-wrap:wrap}',
      '.mm-sec-h b{font-size:12.5px}',
      '.mm-label{font-size:11px;font-weight:600;color:#44506a}',
      '.mm-input{width:100%;min-height:54px;resize:vertical;border:1px solid rgba(23,38,74,.14);border-radius:9px;padding:7px 9px;font-size:12px;font-family:inherit;color:#1b2436;background:#fff;outline:none}',
      '.mm-input:focus{border-color:rgba(56,189,248,.7);box-shadow:0 0 0 2px rgba(56,189,248,.12)}',
      '.mm-grid2{display:grid;grid-template-columns:repeat(2,minmax(0,1fr));gap:8px}',
      '.mm-grid3{display:grid;grid-template-columns:repeat(3,minmax(0,1fr));gap:8px}',
      '.mm-field{display:flex;flex-direction:column;gap:3px;min-width:0}',
      '.mm-actions{display:flex;align-items:center;gap:8px;flex-wrap:wrap}',
      '.mm-check{display:flex;align-items:center;gap:5px;font-size:11px;color:#44506a}',
      '.mm-status{font-size:11px;color:#4a5670;white-space:pre-wrap}',
      '.mm-status.err{color:#a32857}.mm-status.ok{color:#1e7d4f}',
      '.mm-hint{font-size:10px;color:#7a879f;line-height:1.5}',
      '.mm-local{font-size:10.5px;border:1px dashed rgba(56,189,248,.4);border-radius:8px;padding:4px 8px;background:rgba(56,189,248,.05);color:#0b6a8a}',
      '.mm-local.miss{color:#7a879f;border-color:rgba(23,38,74,.14);background:rgba(23,38,74,.02)}',
      '.mm-review{font-size:11.5px;font-weight:700;color:#8a6415;background:rgba(255,196,102,.18);border:1px solid rgba(255,196,102,.5);border-radius:9px;padding:6px 10px}',
      '.mm-badges{display:flex;gap:6px;flex-wrap:wrap;align-items:center}',
      '.mm-mod{font-size:10.5px;font-weight:700;padding:1px 8px;border-radius:9px;border:1px solid rgba(56,189,248,.4);background:rgba(56,189,248,.1);color:#0b6a8a}',
      '.mm-mod.face{background:rgba(124,92,255,.1);border-color:rgba(124,92,255,.35);color:#5b3fd6}',
      '.mm-mod.gesture{background:rgba(16,185,129,.12);border-color:rgba(16,185,129,.4);color:#0f766e}',
      '.mm-mod.speech{background:rgba(47,107,255,.1);border-color:rgba(47,107,255,.35);color:#2453c7}',
      '.mm-mod.sign,.mm-mod.lip{background:rgba(245,158,11,.12);border-color:rgba(245,158,11,.4);color:#8a6415}',
      '.mm-summary{font-size:11.5px;color:#1b2436;background:rgba(47,107,255,.06);border:1px solid rgba(47,107,255,.18);border-radius:9px;padding:7px 9px;word-break:break-word}',
      '.mm-timeline{display:flex;flex-direction:column;gap:4px}',
      '.mm-tl-row{display:flex;align-items:center;gap:6px;flex-wrap:wrap;border:1px solid rgba(23,38,74,.08);border-radius:8px;padding:4px 8px;background:#fff;font-size:11px}',
      '.mm-tl-t{font-family:Consolas,Menlo,monospace;font-size:10px;color:#7a879f;min-width:52px}',
      '.mm-tl-val{font-weight:600;word-break:break-word}',
      '.mm-tl-meta{font-size:10px;color:#7a879f;margin-left:auto}',
      '.mm-meaning{border:1px solid rgba(23,38,74,.08);border-left:3px solid #38bdf8;border-radius:9px;padding:6px 9px;background:#fff;display:flex;flex-direction:column;gap:3px}',
      '.mm-meaning.emergency{border-left-color:#ff5da2;background:rgba(255,93,162,.04)}',
      '.mm-meaning.command{border-left-color:#2f6bff}',
      '.mm-meaning.assistive{border-left-color:#f59e0b}',
      '.mm-meaning.note{border-left-color:#94a3b8}',
      '.mm-meaning-top{display:flex;align-items:center;gap:5px;flex-wrap:wrap}',
      '.mm-kind{font-size:10px;font-weight:700;padding:1px 7px;border-radius:7px;background:rgba(23,38,74,.06);color:#44506a}',
      '.mm-meaning.emergency .mm-kind{background:rgba(255,93,162,.16);color:#a32857}',
      '.mm-meaning.command .mm-kind{background:rgba(47,107,255,.12);color:#2453c7}',
      '.mm-meaning.assistive .mm-kind{background:rgba(245,158,11,.16);color:#8a6415}',
      '.mm-conf{font-size:10px;color:#7a879f}',
      '.mm-meaning-text{font-size:11.5px;word-break:break-word}',
      '.mm-evid{display:flex;gap:4px;flex-wrap:wrap}',
      '.mm-ev{font-size:9.5px;padding:0 6px;border-radius:6px;border:1px solid rgba(56,189,248,.3);background:rgba(56,189,248,.06);color:#0b6a8a;max-width:100%;overflow:hidden;text-overflow:ellipsis;white-space:nowrap}',
      '.mm-conflict{border:1px solid rgba(239,68,68,.35);border-left:4px solid #ef4444;border-radius:10px;background:rgba(239,68,68,.06);padding:7px 10px;display:flex;flex-direction:column;gap:3px}',
      '.mm-conflict-top{display:flex;align-items:center;gap:6px;flex-wrap:wrap}',
      '.mm-conflict-title{font-size:12px;font-weight:700;color:#a32857}',
      '.mm-badge{font-size:9.5px;font-weight:700;padding:1px 7px;border-radius:7px;border:1px solid rgba(23,38,74,.12);background:rgba(23,38,74,.05);color:#44506a}',
      '.mm-badge.high,.mm-badge.critical{background:rgba(255,93,162,.16);border-color:rgba(255,93,162,.4);color:#a32857}',
      '.mm-badge.medium{background:rgba(245,158,11,.18);border-color:rgba(245,158,11,.45);color:#8a6415}',
      '.mm-badge.low{background:rgba(148,163,184,.18);border-color:rgba(148,163,184,.4);color:#4b5563}',
      '.mm-conflict-pair{font-size:11px;font-family:Consolas,Menlo,monospace;word-break:break-all;color:#7f1d1d}',
      '.mm-conflict-ex{font-size:11px;color:#51607a;word-break:break-word}',
      '.mm-chips{display:flex;gap:5px;flex-wrap:wrap}',
      '.mm-chip{font-size:10.5px;padding:1px 8px;border-radius:9px;background:rgba(23,38,74,.06);color:#334155}',
      '.mm-ent-row{display:flex;gap:6px;align-items:flex-start;font-size:11px}',
      '.mm-ent-k{color:#7a879f;min-width:34px;font-size:10.5px;padding-top:1px}',
      '.mm-note{font-size:11px;color:#44506a;border-left:2px solid rgba(56,189,248,.5);padding:2px 8px;background:rgba(56,189,248,.04);border-radius:0 7px 7px 0;word-break:break-word}',
      '.mm-reply{font-size:13px;font-weight:700;color:#0b3b5a;background:linear-gradient(120deg,rgba(56,189,248,.12),rgba(14,165,233,.06));border:1px solid rgba(56,189,248,.35);border-radius:10px;padding:9px 11px;word-break:break-word}',
      '.mm-reply-sub{font-size:10px;color:#7a879f;font-weight:400;margin-top:3px}',
      '.mm-empty{font-size:11px;color:#8b96ab;padding:4px 2px}',
      '.mm-errbox{font-size:11.5px;color:#a32857;background:rgba(255,93,162,.08);border:1px solid rgba(255,93,162,.35);border-radius:9px;padding:7px 10px;word-break:break-word}',
      '.mm-loading{color:#0b6a8a}',
      '@media(max-width:760px){.mm-grid3{grid-template-columns:1fr}.mm-grid2{grid-template-columns:1fr}}'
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
  function num(v, def) { var x = parseFloat(v); return isNaN(x) ? def : x; }
  function clamp01(x) { return x < 0 ? 0 : (x > 1 ? 1 : x); }
  function apiBase() { return window.__xzApiBase || 'http://127.0.0.1:8766'; }

  /* 解析「词|置信度|时间」行（也兼容全角竖线）→ 数组 */
  function parseWordLines(raw, kind, defConf) {
    var out = [];
    var lines = String(raw || '').split(/\r?\n/);
    for (var i = 0; i < lines.length; i++) {
      var line = String(lines[i] || '').replace(/｜/g, '|').trim();
      if (!line) continue;
      var parts = line.split('|');
      var word = String(parts[0] || '').trim();
      if (!word) continue;
      var conf = clamp01(num(parts[1], defConf));
      var t = num(parts[2], 0);
      if (kind === 'sign') {
        out.push({ word: word, confidence: conf, t0: t, t1: t + 1 });
      } else if (kind === 'lip') {
        out.push({ word: word, confidence: conf, t: t });
      } else if (kind === 'face') {
        /* 支持「区域|强度|置信度|时间」或「区域|置信度|时间」 */
        var region = word, strength = 0.4, fconf = conf, ft = t;
        if (parts.length >= 4) {
          strength = clamp01(num(parts[1], 0.4));
          fconf = clamp01(num(parts[2], defConf));
          ft = num(parts[3], 0);
        }
        out.push({ type: 'micro_expression_candidate', region: region, strength: strength, confidence: fconf, t: ft });
      }
    }
    return out;
  }

  /* 组装请求：高级 JSON 作为基座，简单输入区非空字段覆盖/补充 */
  function buildPayload(caseId, fields) {
    var payload = {};
    var adv = String(fields.advancedJson || '').trim();
    if (adv) {
      var parsed = null;
      try { parsed = JSON.parse(adv); } catch (e) { return { error: '高级 JSON 解析失败：' + (e && e.message ? e.message : String(e)) }; }
      if (!parsed || typeof parsed !== 'object' || Array.isArray(parsed)) return { error: '高级 JSON 必须是对象（{...}）' };
      payload = parsed;
    }
    if (caseId && !payload.case_id) payload.case_id = String(caseId);
    var text = String(fields.text || '').trim();
    if (text) payload.text = text;
    var speechText = String(fields.speechText || '').trim();
    if (speechText) {
      var sp = (payload.speech && typeof payload.speech === 'object' && !Array.isArray(payload.speech)) ? payload.speech : {};
      sp.transcript = speechText;
      if (sp.energy == null) sp.energy = 0.8;
      if (sp.t0 == null) sp.t0 = 0;
      payload.speech = sp;
    }
    if (fields.audioSilence === true) payload.audioSilence = true;
    var signs = parseWordLines(fields.signsRaw, 'sign', 0.8);
    var lips = parseWordLines(fields.lipRaw, 'lip', 0.6);
    var faces = parseWordLines(fields.faceRaw, 'face', 0.5);
    if (signs.length) payload.signs = (Array.isArray(payload.signs) ? payload.signs : []).concat(signs);
    if (lips.length) payload.lip = (Array.isArray(payload.lip) ? payload.lip : []).concat(lips);
    if (faces.length) payload.faceEvents = (Array.isArray(payload.faceEvents) ? payload.faceEvents : []).concat(faces);
    return { payload: payload };
  }

  /* 调用后端 /multimodal/understand；返回 { ok:true, data } 或 { ok:false, message, status, notFound } */
  async function callUnderstand(payload) {
    var resp;
    try {
      resp = await fetch(apiBase() + '/multimodal/understand', {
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
  }

  /* 对外：直接分析任意请求体（POST 到 /multimodal/understand） */
  async function analyze(payload) {
    return await callUnderstand(payload || {});
  }

  function explainError(res) {
    res = res || {};
    var msg = String(res.message || res.error || '未知错误');
    if (res.notFound) return '接口 /multimodal/understand 不可用（HTTP ' + (res.status || 404) + '）：后端可能尚未包含「多模态语义融合中心」模块或未重启。';
    return msg;
  }

  /* 本地手势/表情模块探测（只读 window 上的可选模块，不修改它们） */
  function localModuleHint() {
    var hasG = !!(window.XZMultimodalGesture && typeof window.XZMultimodalGesture === 'object');
    var hasF = !!(window.XZMultimodalFace && typeof window.XZMultimodalFace === 'object');
    if (hasG || hasF) {
      var parts = [];
      if (hasG) parts.push('手势模块');
      if (hasF) parts.push('表情/唇语模块');
      return { ok: true, text: '已检测到本地' + parts.join('、') + '（可接入；可在高级 JSON 区粘贴其事件作为 gestures / faceEvents / lip）' };
    }
    return { ok: false, text: '未检测到本地手势/表情模块（可选接入，不影响手工输入与融合分析）' };
  }

  /* ================= 结果渲染 ================= */

  function renderMeanings(container, meanings) {
    var list = Array.isArray(meanings) ? meanings : [];
    if (!list.length) { container.appendChild(el('div', 'mm-empty', '未识别出语义条目。')); return; }
    for (var i = 0; i < list.length; i++) {
      var m = list[i] || {};
      var kind = String(m.kind || 'note');
      var card = el('div', 'mm-meaning ' + kind);
      var top = el('div', 'mm-meaning-top');
      top.appendChild(el('span', 'mm-kind', KIND_LABEL[kind] || kind));
      top.appendChild(el('span', 'mm-conf', '置信度 ' + (num(m.confidence, 0)).toFixed(2)));
      card.appendChild(top);
      card.appendChild(el('div', 'mm-meaning-text', m.text || ''));
      var ev = Array.isArray(m.evidence) ? m.evidence : [];
      if (ev.length) {
        var evBox = el('div', 'mm-evid');
        for (var k = 0; k < ev.length; k++) {
          var tag = el('span', 'mm-ev', clip(ev[k], 90));
          tag.title = String(ev[k]);
          evBox.appendChild(tag);
        }
        card.appendChild(evBox);
      }
      container.appendChild(card);
    }
  }

  function renderConflicts(container, conflicts) {
    var list = Array.isArray(conflicts) ? conflicts : [];
    if (!list.length) { container.appendChild(el('div', 'mm-empty', '未检测到跨模态冲突。')); return; }
    for (var i = 0; i < list.length; i++) {
      var c = list[i] || {};
      var type = String(c.type || 'other');
      var sev = String(c.severity || 'medium');
      var card = el('div', 'mm-conflict');
      var top = el('div', 'mm-conflict-top');
      top.appendChild(el('span', 'mm-conflict-title', CONFLICT_LABEL[type] || type));
      top.appendChild(el('span', 'mm-badge ' + sev, '严重度：' + (SEV_LABEL[sev] || sev)));
      card.appendChild(top);
      card.appendChild(el('div', 'mm-conflict-pair', 'A: ' + String(c.a == null ? '' : c.a)));
      card.appendChild(el('div', 'mm-conflict-pair', 'B: ' + String(c.b == null ? '' : c.b)));
      card.appendChild(el('div', 'mm-conflict-ex', c.explanation || ''));
      container.appendChild(card);
    }
  }

  function renderTimeline(container, timeline) {
    var list = Array.isArray(timeline) ? timeline : [];
    if (!list.length) { container.appendChild(el('div', 'mm-empty', '时间线为空。')); return; }
    var wrap = el('div', 'mm-timeline');
    for (var i = 0; i < list.length; i++) {
      var e = list[i] || {};
      var mod = String(e.modality || '');
      var row = el('div', 'mm-tl-row');
      row.appendChild(el('span', 'mm-tl-t', num(e.t, 0).toFixed(2) + 's'));
      row.appendChild(el('span', 'mm-mod ' + mod, MODALITY_LABEL[mod] || mod));
      row.appendChild(el('span', 'mm-tl-val', (e.event || '') + '：' + (e.value || '')));
      var meta = '置信度 ' + num(e.confidence, 0).toFixed(2);
      if (mod === 'face' && e.strength != null) meta += ' · 强度 ' + num(e.strength, 0).toFixed(2);
      row.appendChild(el('span', 'mm-tl-meta', meta));
      wrap.appendChild(row);
    }
    container.appendChild(wrap);
  }

  function renderEntities(container, entities) {
    var ent = (entities && typeof entities === 'object') ? entities : {};
    var rows = [['person', '人物'], ['place', '地点'], ['time', '时间'], ['quantity', '数量']];
    var any = false;
    for (var i = 0; i < rows.length; i++) {
      var arr = Array.isArray(ent[rows[i][0]]) ? ent[rows[i][0]] : [];
      if (!arr.length) continue;
      any = true;
      var row = el('div', 'mm-ent-row');
      row.appendChild(el('span', 'mm-ent-k', rows[i][1]));
      var chips = el('div', 'mm-chips');
      for (var k = 0; k < arr.length; k++) chips.appendChild(el('span', 'mm-chip', arr[k]));
      row.appendChild(chips);
      container.appendChild(row);
    }
    if (!any) container.appendChild(el('div', 'mm-empty', '未抽取到人物/地点/时间/数量实体。'));
  }

  function renderResults(box, data) {
    clear(box);
    if (!data || typeof data !== 'object') {
      box.appendChild(el('div', 'mm-errbox', '后端返回内容为空。'));
      return;
    }

    /* 需人工复核提示 */
    if (data.requires_human_review !== false) {
      box.appendChild(el('div', 'mm-review', '需人工复核：本结果仅作辅助，不构成事实认定、情绪判断或真伪结论；涉及紧急情况请人工核实并按流程处置。'));
    }

    /* 摘要 */
    if (data.summary) box.appendChild(el('div', 'mm-summary', data.summary));

    /* 模态徽章 */
    var mods = Array.isArray(data.modalities_present) ? data.modalities_present : [];
    var secMods = el('div', 'mm-sec');
    var hMods = el('div', 'mm-sec-h');
    hMods.appendChild(el('b', '', '参与模态'));
    hMods.appendChild(el('span', 'mm-badge', mods.length + ' 类'));
    secMods.appendChild(hMods);
    if (mods.length) {
      var badges = el('div', 'mm-badges');
      for (var i = 0; i < mods.length; i++) {
        var m = String(mods[i]);
        badges.appendChild(el('span', 'mm-mod ' + m, MODALITY_LABEL[m] || m));
      }
      secMods.appendChild(badges);
    } else {
      secMods.appendChild(el('div', 'mm-empty', '无模态。'));
    }
    box.appendChild(secMods);

    /* 无障碍应答建议 */
    var acc = (data.accessible && typeof data.accessible === 'object') ? data.accessible : null;
    var secReply = el('div', 'mm-sec');
    var hReply = el('div', 'mm-sec-h');
    hReply.appendChild(el('b', '', '无障碍应答建议'));
    hReply.appendChild(el('span', 'mm-badge', '大模型生成 · 须人工确认'));
    secReply.appendChild(hReply);
    if (acc && acc.reply_text) {
      var rb = el('div', 'mm-reply');
      rb.appendChild(el('div', '', acc.reply_text));
      rb.appendChild(el('div', 'mm-reply-sub', '大字 / 语音文本：' + String(acc.large_text || acc.tts_text || acc.reply_text)));
      secReply.appendChild(rb);
    } else {
      secReply.appendChild(el('div', 'mm-empty', '无可用的应答建议。'));
    }
    box.appendChild(secReply);

    /* 跨模态冲突（红卡） */
    var secConf = el('div', 'mm-sec');
    var hConf = el('div', 'mm-sec-h');
    hConf.appendChild(el('b', '', '跨模态冲突'));
    var nConf = Array.isArray(data.conflicts) ? data.conflicts.length : 0;
    var cb = el('span', 'mm-badge ' + (nConf ? 'high' : 'low'), nConf + ' 项');
    hConf.appendChild(cb);
    secConf.appendChild(hConf);
    renderConflicts(secConf, data.conflicts);
    box.appendChild(secConf);

    /* 语义归类 */
    var secMean = el('div', 'mm-sec');
    var hMean = el('div', 'mm-sec-h');
    hMean.appendChild(el('b', '', '语义归类'));
    hMean.appendChild(el('span', 'mm-badge', (Array.isArray(data.meanings) ? data.meanings.length : 0) + ' 条'));
    secMean.appendChild(hMean);
    renderMeanings(secMean, data.meanings);
    box.appendChild(secMean);

    /* 统一时间线 */
    var secTl = el('div', 'mm-sec');
    var hTl = el('div', 'mm-sec-h');
    hTl.appendChild(el('b', '', '统一事件时间线'));
    hTl.appendChild(el('span', 'mm-badge', (Array.isArray(data.timeline) ? data.timeline.length : 0) + ' 个事件'));
    secTl.appendChild(hTl);
    renderTimeline(secTl, data.timeline);
    box.appendChild(secTl);

    /* 关键词与实体 */
    var secKw = el('div', 'mm-sec');
    var hKw = el('div', 'mm-sec-h');
    hKw.appendChild(el('b', '', '关键词与实体'));
    secKw.appendChild(hKw);
    var kws = Array.isArray(data.keywords) ? data.keywords : [];
    if (kws.length) {
      var kwBox = el('div', 'mm-chips');
      for (var j = 0; j < kws.length; j++) kwBox.appendChild(el('span', 'mm-chip', kws[j]));
      secKw.appendChild(kwBox);
    } else {
      secKw.appendChild(el('div', 'mm-empty', '无关键词。'));
    }
    renderEntities(secKw, data.entities);
    box.appendChild(secKw);

    /* 笔记（带模态来源） */
    var secNotes = el('div', 'mm-sec');
    var hNotes = el('div', 'mm-sec-h');
    hNotes.appendChild(el('b', '', '笔记与线索'));
    hNotes.appendChild(el('span', 'mm-badge', (Array.isArray(data.notes) ? data.notes.length : 0) + ' 条'));
    secNotes.appendChild(hNotes);
    var notes = Array.isArray(data.notes) ? data.notes : [];
    if (!notes.length) secNotes.appendChild(el('div', 'mm-empty', '无笔记。'));
    for (var n = 0; n < notes.length; n++) secNotes.appendChild(el('div', 'mm-note', notes[n]));
    box.appendChild(secNotes);
  }

  /* ================= 面板挂载 ================= */

  function attachCaseDetail(box, caseId) {
    if (!box) return null;
    injectStyle();
    var cid = caseId ? String(caseId) : '';

    /* 幂等：已挂载则复用；切换案件时更新 caseId 并清空旧结果 */
    var existing = (typeof box.querySelector === 'function') ? box.querySelector('.mm-root') : null;
    if (existing && existing.__xzMultimodal) {
      var old = existing.__xzMultimodal;
      if (String(old.caseId) !== cid) {
        old.caseId = cid;
        try { existing.setAttribute('data-case', cid); } catch (e0) {}
        old.resetForCase();
      }
      return existing;
    }

    var root = el('div', 'mm-root');
    root.setAttribute('data-case', cid);
    var st = { disposed: false, caseId: cid, busy: false, data: null };

    /* 头部 */
    var head = el('div', 'mm-head');
    head.appendChild(el('b', 'mm-title', '多模态语义融合中心 · 大模型语义融合（需配置大模型）'));
    head.appendChild(el('span', 'mm-sub', '文本 / 语音转写 / 手势 / 手语 / 唇语 / 表情线索 → 程序整理统一事件流，大模型完成语义理解与冲突判断（仅辅助，须人工复核）'));
    var tools = el('div', 'mm-tools');
    var btnHelp = el('button', 'mm-btn', '帮助');
    btnHelp.type = 'button'; btnHelp.title = '查看输入格式与结果含义';
    var btnRefreshLocal = el('button', 'mm-btn', '检查本地模块');
    btnRefreshLocal.type = 'button'; btnRefreshLocal.title = '检测页面是否存在本地手势/表情模块';
    tools.appendChild(btnHelp); tools.appendChild(btnRefreshLocal);
    head.appendChild(tools);
    root.appendChild(head);

    /* 帮助 */
    var helpBox = el('div', 'mm-sec');
    helpBox.hidden = true;
    [
      '1）文字：输入文字陈述/指令；语音转写：输入 ASR 转写文本（默认能量 0.8，可在高级 JSON 区调整 energy/t0/audioSilence）。',
      '2）手语词 / 唇语词 / 表情线索：每行一条，格式「词|置信度|时间」，例如「帮助|0.85|1.0」；表情线索支持「区域|强度|置信度|时间」或「区域|置信度|时间」。',
      '3）高级 JSON 区：可直接粘贴完整请求体（可含 gestures、speech.energy、audioSilence、nlu 等）；简单输入区中非空字段会补充/覆盖到 JSON 上。',
      '4）语义理解（语义归类、跨模态冲突、关键词/实体、无障碍应答、摘要）全部由大模型完成，需先在后端配置大模型；模型未配置或调用失败会直接报错并显示原因。',
      '5）所有语义与冲突均需人工复核；表情线索仅作并列观察，不形成情绪/真伪结论。'
    ].forEach(function (line) { helpBox.appendChild(el('div', 'mm-hint', line)); });
    root.appendChild(helpBox);

    /* 本地模块提示 */
    var localBox = el('div', 'mm-local');
    root.appendChild(localBox);
    function refreshLocal() {
      var h = localModuleHint();
      localBox.textContent = h.text;
      localBox.className = 'mm-local' + (h.ok ? '' : ' miss');
    }
    refreshLocal();

    /* 输入区 */
    var secIn = el('div', 'mm-sec');
    var hIn = el('div', 'mm-sec-h');
    hIn.appendChild(el('b', '', '输入线索'));
    secIn.appendChild(hIn);

    var fText = el('div', 'mm-field');
    fText.appendChild(el('div', 'mm-label', '文字陈述 / 指令'));
    var textarea = document.createElement('textarea');
    textarea.className = 'mm-input'; textarea.rows = 2; textarea.spellcheck = false;
    textarea.placeholder = '例如：请帮助我，我在仓库门口受伤了';
    fText.appendChild(textarea);
    secIn.appendChild(fText);

    var fSpeech = el('div', 'mm-field');
    fSpeech.appendChild(el('div', 'mm-label', '语音转写文本（ASR transcript）'));
    var speechArea = document.createElement('textarea');
    speechArea.className = 'mm-input'; speechArea.rows = 2; speechArea.spellcheck = false;
    speechArea.placeholder = '例如：没有（或完整的语音转写内容）';
    fSpeech.appendChild(speechArea);
    secIn.appendChild(fSpeech);

    var grid = el('div', 'mm-grid3');
    function makeField(label, placeholder, rows) {
      var f = el('div', 'mm-field');
      f.appendChild(el('div', 'mm-label', label));
      var ta = document.createElement('textarea');
      ta.className = 'mm-input'; ta.rows = rows; ta.spellcheck = false;
      ta.placeholder = placeholder;
      f.appendChild(ta);
      grid.appendChild(f);
      return ta;
    }
    var signArea = makeField('手语词（每行 词|置信度|时间）', '帮助|0.85|1.0', 3);
    var lipArea = makeField('唇语词（每行 词|置信度|时间）', '是|0.6|1.5', 3);
    var faceArea = makeField('表情线索（区域|强度|置信度|时间）', 'mouth|0.4|0.5|1.4', 3);
    secIn.appendChild(grid);

    var fAdv = el('div', 'mm-field');
    fAdv.appendChild(el('div', 'mm-label', '高级 JSON 区（可选：gestures / speech.energy / audioSilence / nlu 等）'));
    var advArea = document.createElement('textarea');
    advArea.className = 'mm-input'; advArea.rows = 2; advArea.spellcheck = false;
    advArea.placeholder = '{"gestures":[{"label":"swipe_left","confidence":0.9,"t":1.2}],"speech":{"transcript":"...","energy":0.7,"t0":1.0},"audioSilence":false}';
    fAdv.appendChild(advArea);
    secIn.appendChild(fAdv);

    var actions = el('div', 'mm-actions');
    var btnRun = el('button', 'mm-btn primary', '开始融合分析');
    btnRun.type = 'button';
    var btnClear = el('button', 'mm-btn', '清空');
    btnClear.type = 'button';
    var chkLabel = el('label', 'mm-check');
    var chkSilence = document.createElement('input');
    chkSilence.type = 'checkbox';
    chkLabel.appendChild(chkSilence);
    chkLabel.appendChild(el('span', '', '标记音频静音（audioSilence）'));
    actions.appendChild(btnRun); actions.appendChild(btnClear); actions.appendChild(chkLabel);
    secIn.appendChild(actions);

    var statusLine = el('div', 'mm-status', '就绪：填写线索后点击「开始融合分析」。');
    secIn.appendChild(statusLine);
    secIn.appendChild(el('div', 'mm-hint', '表情线索仅作并列观察，不形成情绪/真伪结论；所有结果仅作辅助，须人工复核。'));
    root.appendChild(secIn);

    /* 结果区 */
    var resultsBox = el('div', 'mm-results');
    resultsBox.appendChild(el('div', 'mm-empty', '尚未分析。'));
    root.appendChild(resultsBox);

    function setStatus(m, c) { statusLine.textContent = m || ''; statusLine.className = 'mm-status' + (c ? ' ' + c : ''); }

    function resetForCase() {
      st.busy = false;
      btnRun.disabled = false;
      btnRun.textContent = '开始融合分析';
      textarea.value = ''; speechArea.value = ''; signArea.value = ''; lipArea.value = ''; faceArea.value = ''; advArea.value = '';
      chkSilence.checked = false;
      clear(resultsBox);
      resultsBox.appendChild(el('div', 'mm-empty', '已切换案件，请输入线索后点击「开始融合分析」。'));
      setStatus('已切换案件（' + clip(st.caseId, 24) + '），就绪。', '');
    }
    st.resetForCase = resetForCase;

    async function runAnalyze() {
      if (st.busy || st.disposed) return;
      var built = buildPayload(st.caseId, {
        text: textarea.value,
        speechText: speechArea.value,
        signsRaw: signArea.value,
        lipRaw: lipArea.value,
        faceRaw: faceArea.value,
        advancedJson: advArea.value,
        audioSilence: !!chkSilence.checked
      });
      if (built.error) {
        clear(resultsBox);
        resultsBox.appendChild(el('div', 'mm-errbox', built.error));
        setStatus(built.error, 'err');
        return;
      }
      var payload = built.payload;
      var hasAny = false;
      ['text', 'speech', 'signs', 'lip', 'gestures', 'faceEvents'].forEach(function (k) {
        if (payload[k] != null && (!Array.isArray(payload[k]) || payload[k].length > 0)) hasAny = true;
      });
      if (!hasAny) {
        setStatus('请至少填写一种线索（文字 / 语音转写 / 手语词 / 唇语词 / 表情线索 / 高级 JSON）。', 'err');
        try { if (textarea.focus) textarea.focus(); } catch (e1) {}
        return;
      }
      var reqCase = String(st.caseId);
      st.busy = true;
      btnRun.disabled = true;
      btnRun.textContent = '融合分析中…';
      setStatus('正在调用大模型进行多模态语义融合…', '');
      clear(resultsBox);
      resultsBox.appendChild(el('div', 'mm-empty mm-loading', '正在调用 /multimodal/understand …'));

      var res = await callUnderstand(payload);
      if (st.disposed) return;
      st.busy = false;
      btnRun.disabled = false;
      btnRun.textContent = '开始融合分析';
      if (String(st.caseId) !== reqCase) return; /* 请求期间切换案件：丢弃旧响应 */

      if (!res || !res.ok) {
        st.data = null;
        clear(resultsBox);
        var msg = explainError(res);
        resultsBox.appendChild(el('div', 'mm-errbox', '分析失败：' + msg));
        setStatus('分析失败：' + msg, 'err');
        return;
      }
      var data = (res.data && typeof res.data === 'object') ? res.data : {};
      st.data = data;
      renderResults(resultsBox, data);
      var mods = Array.isArray(data.modalities_present) ? data.modalities_present.length : 0;
      var confs = Array.isArray(data.conflicts) ? data.conflicts.length : 0;
      setStatus('分析完成：' + mods + ' 类模态 · ' + confs + ' 项冲突。', confs > 0 ? 'err' : 'ok');
    }

    btnRun.onclick = function () { runAnalyze(); };
    btnHelp.onclick = function () { helpBox.hidden = !helpBox.hidden; };
    btnRefreshLocal.onclick = refreshLocal;
    btnClear.onclick = function () {
      if (st.busy) return;
      textarea.value = ''; speechArea.value = ''; signArea.value = ''; lipArea.value = ''; faceArea.value = ''; advArea.value = '';
      chkSilence.checked = false;
      st.data = null;
      clear(resultsBox);
      resultsBox.appendChild(el('div', 'mm-empty', '已清空，请输入线索后重新分析。'));
      setStatus('已清空输入。', '');
    };

    root.__xzMultimodal = st;
    box.appendChild(root);
    if (typeof xregisterDetailCleanup === 'function') xregisterDetailCleanup(function () { st.disposed = true; });
    return root;
  }

  window.XzMultimodal = {
    attachCaseDetail: attachCaseDetail,
    analyze: analyze,
    state: function () { return { stylesInjected: injected }; },
    /* 以下为纯函数（供 Node 自测与其它脚本复用） */
    _parseWordLines: parseWordLines,
    _buildPayload: buildPayload,
    _explainError: explainError,
    _localModuleHint: localModuleHint
  };
})();
