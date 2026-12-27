/* innov_autoclue.js - 犀照「多模态线索自动采集器」（双端同源）
 * 功能：把已有的「言景核验 / 多模态语义融合 / 手势·手语·表情·唇语事件」结构化结果，
 *       按纯规则（不使用语言模型）自动抽取为线索，并通过后端 /clues/add 幂等写入
 *       「询问线索时间线」（表 inquiry_clues；modality 合法集 speech|sign|gesture|lip|face|text|manual）。
 *
 * API（window.XZAutoClue / Node module.exports）：
 *   XZAutoClue.ingest(source, data, opts) -> Promise<{ok, source, case_id, added, deduped, skipped, errors, clues, ...}>
 *       source: 'testimony' | 'multimodal' | 'events'
 *       opts: {case_id?, dryRun?, max?（默认30）, minConfidence?（events 默认0.3）, noDedup?}
 *   XZAutoClue.attachCaseDetail(box, caseId) -> 面板（幂等）
 *   XZAutoClue.listClues(opts) -> 调 /clues/list
 *   XZAutoClue._core -> 纯函数（抽取/构造/哈希/解析），便于 Node 自测
 *
 * 幂等设计：clue_uid = "ac_" + 16位hex（FNV-1a 32 双通道），输入键为
 *   source|case_id|modality|kind|label|payload关键字段|ts或事件t；
 *   同一份结果重复采集生成相同 clue_uid，由后端 (case_id, clue_uid) 唯一索引去重并返回 dedup:true。
 *   规则仅抽取结构化字段，不做语义臆测；所有线索均为辅助观察，须人工复核。
 * 安全：所有动态文本一律 textContent 渲染，不拼接 HTML（防 XSS）。
 */
(function () {
  'use strict';
  if (typeof window !== 'undefined' && window.XZAutoClue && window.XZAutoClue.ingest) return;

  var STYLE_ID = 'xzAutoClueStyle';
  var injected = false;

  /* 合法模态集（与后端 xz_clues.c 保持一致）与中文标签 */
  var MODALITIES = ['speech', 'sign', 'gesture', 'lip', 'face', 'text', 'manual'];
  var MODALITY_LABEL = {
    speech: '语音', sign: '手语', gesture: '手势', lip: '唇语',
    face: '表情', text: '文本', manual: '人工'
  };
  var SOURCES = ['testimony', 'multimodal', 'events'];
  var SOURCE_LABEL = { testimony: '言景核验结果', multimodal: '多模态融合结果', events: '事件数组' };

  /* 言景核验：claim 类型 / 极性中文，用于兜底拼接简述 */
  var CLAIM_TYPE_LABEL = { visibility: '可见性', location: '位置', distance: '距离' };
  var POLARITY_LABEL = { sees: '看到', not_sees: '未看到', is_at: '位于', distance: '距离' };

  /* 多模态冲突：severity -> confidence */
  var SEVERITY_CONF = { critical: 0.85, high: 0.85, medium: 0.7, low: 0.5 };

  /* 事件 type -> modality 映射（含本地表情/手势引擎的常见事件类型） */
  var EVENT_MODALITY = {
    face: 'face',
    micro_expression_candidate: 'face',
    silent_speech_candidate: 'face',
    blink: 'face',
    brow_move: 'face',
    mouth_open: 'face',
    mouth_close: 'face',
    mouth_wide: 'face',
    mouth_corner_up: 'face',
    lip_active: 'lip',
    sign_word: 'sign',
    sign: 'sign',
    gesture: 'gesture',
    lip: 'lip',
    lip_word: 'lip',
    speech_text: 'speech',
    speech: 'speech'
  };
  var REGION_LABEL = { mouth: '嘴部', eye: '眼部', brow: '眉部', cheek: '颊部', face: '面部' };
  var GESTURE_LABEL = {
    swipe_left: '左滑', swipe_right: '右滑', swipe_up: '上滑', swipe_down: '下滑',
    point: '指向', pinch: '捏合', fist: '握拳', open_palm: '张掌', wave: '挥手',
    thumb_up: '点赞', thumb_down: '倒赞', ok: 'OK手势', unknown: '未知手势'
  };
  var FACE_EVENT_LABEL = {
    blink: '眨眼线索', brow_move: '眉动线索', mouth_open: '张口线索',
    mouth_close: '闭口线索', mouth_wide: '口型变宽线索', mouth_corner_up: '嘴角上扬线索',
    lip_active: '规律唇动线索'
  };

  /* 面板 placeholder（各来源示例） */
  var PLACEHOLDERS = {
    testimony: '{"results":[{"id":"s1","speaker":"证人A","text":"我看到张三蹲在冰箱旁边，离我大约3米","status":"contradicted","confidence":0.86,"claims":[{"type":"visibility","polarity":"sees","status":"contradicted","visible_ratio":0.12,"blockers":["冰箱"],"distance_m":5.2,"claimed_m":3,"subject":"张三","target":"张三","place":"门口","explanation":"视线被冰箱遮挡，可见比例仅 0.12"}]}]}',
    multimodal: '{"conflicts":[{"type":"speech_lip_mismatch","a":"speech(没有)","b":"lip(是)","explanation":"语音转写为否定，唇语识别为肯定","severity":"high"}],"meanings":[{"kind":"emergency","text":"被询问人持续做出求助语义表达","confidence":0.9,"evidence":["speech:没有","lip:是"]}]}',
    events: '[{"type":"micro_expression_candidate","region":"mouth","direction":"open","strength":0.4,"confidence":0.62,"t":1200},{"type":"silent_speech_candidate","region":"mouth","strength":0.45,"confidence":0.55,"t":2500},{"type":"sign_word","word":"帮助","confidence":0.85,"t":3100},{"type":"gesture","label":"swipe_left","confidence":0.9,"t":3600},{"type":"lip","word":"是","confidence":0.6,"t":4000}]'
  };

  /* ================= 基础工具 ================= */

  function str(v) { return v == null ? '' : String(v); }
  function num(v, def) { if (v == null || v === '') return def; var n = Number(v); return isFinite(n) ? n : def; }
  function clamp01(x) { x = Number(x); if (!isFinite(x)) return 0; return x < 0 ? 0 : (x > 1 ? 1 : x); }
  function clip(s, n) { s = String(s == null ? '' : s); return s.length > n ? s.slice(0, n) + '…' : s; }
  function fmtNum(x) {
    var v = Math.round(Number(x) * 100) / 100;
    if (!isFinite(v)) return '';
    return String(v);
  }
  /* UTF-8 字节长度（不依赖 Buffer/TextEncoder，双端通用） */
  function utf8Len(s) {
    s = String(s == null ? '' : s);
    var n = 0, i, c;
    for (i = 0; i < s.length; i++) {
      c = s.charCodeAt(i);
      if (c < 0x80) n += 1;
      else if (c < 0x800) n += 2;
      else if (c >= 0xD800 && c <= 0xDBFF && i + 1 < s.length && s.charCodeAt(i + 1) >= 0xDC00 && s.charCodeAt(i + 1) <= 0xDFFF) { n += 4; i++; }
      else n += 3;
    }
    return n;
  }
  /* 按 UTF-8 字节上限裁剪字符串（超限时以 … 结尾） */
  function clipUtf8(s, maxBytes) {
    s = String(s == null ? '' : s);
    maxBytes = maxBytes == null ? 256 : maxBytes;
    if (utf8Len(s) <= maxBytes) return s;
    var limit = Math.max(1, maxBytes - 3);
    var out = '', used = 0, i, c, b;
    for (i = 0; i < s.length; i++) {
      c = s.charCodeAt(i);
      if (c < 0x80) b = 1;
      else if (c < 0x800) b = 2;
      else if (c >= 0xD800 && c <= 0xDBFF && i + 1 < s.length && s.charCodeAt(i + 1) >= 0xDC00 && s.charCodeAt(i + 1) <= 0xDFFF) { b = 4; }
      else b = 3;
      if (used + b > limit) break;
      if (b === 4) { out += s.charAt(i) + s.charAt(i + 1); i++; }
      else out += s.charAt(i);
      used += b;
    }
    return out + '…';
  }
  function safeJson(o) {
    try { return JSON.stringify(o); } catch (e) { return 'null'; }
  }
  function deepPlain(o, depth) {
    if (o == null) return o;
    var t = typeof o;
    if (t === 'string') return o;
    if (t === 'number' || t === 'boolean') return isFinite(o) || t === 'boolean' ? o : null;
    if (t !== 'object') return null;
    if (depth <= 0) return clipUtf8(safeJson(o), 120);
    var i, out;
    if (Object.prototype.toString.call(o) === '[object Array]') {
      out = [];
      for (i = 0; i < o.length && i < 24; i++) out.push(deepPlain(o[i], depth - 1));
      if (o.length > 24) out.push('…共' + o.length + '项');
      return out;
    }
    out = {};
    var k;
    for (k in o) {
      if (!Object.prototype.hasOwnProperty.call(o, k)) continue;
      out[k] = deepPlain(o[k], depth - 1);
    }
    return out;
  }
  function shrinkStrings(o, maxChars, depth) {
    if (o == null) return o;
    var t = typeof o;
    if (t === 'string') return clipUtf8(o, Math.max(8, maxChars * 3));
    if (t === 'number' || t === 'boolean') return o;
    if (t !== 'object') return null;
    if (depth <= 0) return clipUtf8(safeJson(o), Math.max(24, maxChars * 3));
    var i, out, k;
    if (Object.prototype.toString.call(o) === '[object Array]') {
      out = [];
      for (i = 0; i < o.length && i < 32; i++) out.push(shrinkStrings(o[i], maxChars, depth - 1));
      return out;
    }
    out = {};
    for (k in o) {
      if (!Object.prototype.hasOwnProperty.call(o, k)) continue;
      out[k] = shrinkStrings(o[k], maxChars, depth - 1);
    }
    return out;
  }
  /* payload 上限 4KB：超限时逐级裁剪字符串字段，最后回退为 {truncated:true, brief} */
  function fitPayload(p, maxBytes) {
    maxBytes = maxBytes || 4096;
    if (p == null) return {};
    function sz(o) { return utf8Len(safeJson(o)); }
    try { if (sz(p) <= maxBytes) return p; } catch (e0) { /* 继续降级 */ }
    var shrunk = deepPlain(p, 3);
    if (sz(shrunk) <= maxBytes) return shrunk;
    shrunk = shrinkStrings(shrunk, 160, 4);
    if (sz(shrunk) <= maxBytes) return shrunk;
    shrunk = shrinkStrings(shrunk, 48, 4);
    if (sz(shrunk) <= maxBytes) return shrunk;
    var brief = clipUtf8(safeJson(deepPlain(p, 3)), Math.max(64, maxBytes - 96));
    var out = { truncated: true, brief: brief };
    var guard = 0;
    while (sz(out) > maxBytes && guard++ < 16 && out.brief.length > 8) {
      out.brief = clipUtf8(out.brief, Math.max(16, Math.floor(utf8Len(out.brief) * 0.6)));
    }
    if (sz(out) > maxBytes) return { truncated: true };
    return out;
  }

  /* ================= 幂等哈希 ================= */

  /* FNV-1a 32bit（用 Math.imul 保证 32 位乘法） */
  function fnv1a32(s, seed) {
    var h = (seed >>> 0);
    for (var i = 0; i < s.length; i++) {
      h ^= (s.charCodeAt(i) & 0xff);
      h = Math.imul(h, 16777619) >>> 0;
    }
    return h >>> 0;
  }
  function hex8(n) {
    var s = (n >>> 0).toString(16);
    while (s.length < 8) s = '0' + s;
    return s;
  }

  /* payload「关键字段」：按固定顺序拼接，保证同输入稳定、不同输入可区分 */
  function uidKeyParts(clue) {
    var p = (clue && clue.payload && typeof clue.payload === 'object') ? clue.payload : {};
    var keys = [
      'result_id', 'speaker', 'text', 'status', 'result_status',
      'type', 'polarity', 'region', 'word', 'label', 't', 't0',
      'target', 'place', 'a', 'b', 'conflict_type', 'severity',
      'explanation', 'strength', 'direction'
    ];
    var parts = [], i, k, v;
    for (i = 0; i < keys.length; i++) {
      k = keys[i]; v = p[k];
      if (v == null || v === '') continue;
      parts.push(k + '=' + (typeof v === 'object' ? safeJson(v) : String(v)));
    }
    if (p.claim && typeof p.claim === 'object') {
      var ck = ['type', 'polarity', 'status', 'subject', 'target', 'place'];
      for (i = 0; i < ck.length; i++) {
        k = ck[i]; v = p.claim[k];
        if (v == null || v === '') continue;
        parts.push('claim.' + k + '=' + String(v));
      }
    }
    return parts.join('|');
  }

  /* 轻量稳定哈希：ac_<16位hex>，输入键 = source|case_id|modality|kind|label|payload关键字段|ts或事件t */
  function stableUid(source, caseId, clue) {
    clue = clue || {};
    var key = [
      str(source), str(caseId), str(clue.modality).toLowerCase(), str(clue.kind),
      str(clue.label), uidKeyParts(clue), clue.ts != null ? str(clue.ts) : ''
    ].join('\u0001');
    var h1 = fnv1a32(key, 2166136261);
    var h2 = fnv1a32(key + '\u0002#autoclue', 5381);
    return 'ac_' + hex8(h1) + hex8(h2);
  }

  /* 构造待入库线索（校验 modality/label，裁剪 label≤256B、payload≤4KB，生成 clue_uid） */
  function buildClue(source, caseId, raw, opts) {
    raw = (raw && typeof raw === 'object') ? raw : {};
    opts = opts || {};
    var cid = str(caseId || raw.case_id).trim();
    if (!cid) return null;
    var modality = str(raw.modality).trim().toLowerCase();
    if (MODALITIES.indexOf(modality) < 0) return null;
    var label = clipUtf8(str(raw.label).trim(), 256);
    if (!label) return null;
    var kind = str(raw.kind).trim() || 'note';
    var conf = clamp01(num(raw.confidence, 0.5));
    var src = str(source).trim().toLowerCase();
    var payload = fitPayload(raw.payload == null ? {} : raw.payload, 4096);
    var clue = {
      case_id: cid,
      modality: modality,
      kind: kind,
      label: label,
      confidence: conf,
      source: 'autoclue:' + src,
      payload: payload
    };
    if (raw.ts != null && str(raw.ts).trim()) clue.ts = str(raw.ts).trim();
    if (!opts.noDedup) {
      clue.clue_uid = stableUid(src, cid, {
        modality: modality, kind: kind, label: label, payload: payload, ts: clue.ts
      });
    }
    return clue;
  }

  /* ================= 抽取规则 1：言景核验（testimony） ================= */

  function blockersText(b) {
    if (Array.isArray(b)) {
      var arr = [];
      for (var i = 0; i < b.length; i++) if (b[i] != null && b[i] !== '') arr.push(str(b[i]));
      return arr.join('、');
    }
    if (typeof b === 'string') return b.trim();
    return '';
  }

  function claimTypeTxt(t) {
    var k = str(t).toLowerCase();
    return CLAIM_TYPE_LABEL[k] || str(t);
  }
  function polarityTxt(p) {
    var k = str(p).toLowerCase();
    return POLARITY_LABEL[k] || str(p);
  }

  /* claim 简述：优先 explanation，否则由 类型/极性/主体/客体/地点/遮挡/距离 拼装 */
  function briefFromClaim(c) {
    c = c || {};
    var exp = str(c.explanation).replace(/\s+/g, ' ').trim();
    if (exp) return exp;
    var seg = [];
    var tp = claimTypeTxt(c.type); if (tp) seg.push(tp);
    var pol = polarityTxt(c.polarity); if (pol) seg.push(pol);
    if (c.subject) seg.push(str(c.subject));
    if (c.target) seg.push('→' + str(c.target));
    if (c.place) seg.push('@' + str(c.place));
    var bl = blockersText(c.blockers); if (bl) seg.push('遮挡：' + bl);
    var dm = num(c.distance_m, null), cm = num(c.claimed_m, null);
    if (dm != null) seg.push('实测距离' + fmtNum(dm) + 'm' + (cm != null ? '（陈述' + fmtNum(cm) + 'm）' : ''));
    else if (cm != null) seg.push('陈述距离' + fmtNum(cm) + 'm');
    if (c.visible_ratio != null && isFinite(Number(c.visible_ratio))) seg.push('可见比例' + fmtNum(c.visible_ratio));
    return seg.join(' ').trim();
  }

  function testimonyConf(r) {
    var raw = r && r.confidence;
    if (raw == null || raw === '') return 0.8;
    var n = Number(raw);
    if (!isFinite(n)) return 0.8;
    if (n > 1) n = n / 100; /* 容错：0-100 百分数 */
    return clamp01(n);
  }

  function testimonyClaimClue(r, c) {
    var st = str(c && c.status).toLowerCase();
    if (st !== 'contradicted' && st !== 'questionable') return null;
    var kind = st === 'contradicted' ? 'testimony_contradiction' : 'testimony_questionable';
    var prefix = st === 'contradicted' ? '言景核验矛盾：' : '言景核验存疑：';
    var brief = briefFromClaim(c) || (str(c.subject) + ' ' + str(c.target)).trim() || '空间断言';
    var labelBrief = clip(brief, 60);
    var bl = blockersText(c.blockers);
    if (bl && labelBrief.indexOf(bl) < 0) labelBrief += '｜遮挡：' + clip(bl, 24);
    var payload = {
      source: 'testimony',
      result_id: r.id != null ? r.id : null,
      speaker: str(r.speaker),
      result_status: str(r.status),
      status: st,
      text: clip(str(r.text), 400),
      claim: {
        type: str(c.type),
        polarity: str(c.polarity),
        status: st,
        subject: str(c.subject),
        target: str(c.target),
        place: str(c.place),
        visible_ratio: (c.visible_ratio != null && isFinite(Number(c.visible_ratio))) ? Number(c.visible_ratio) : null,
        blockers: Array.isArray(c.blockers) ? c.blockers.slice(0, 8).map(String) : (c.blockers ? String(c.blockers) : ''),
        distance_m: (c.distance_m != null && isFinite(Number(c.distance_m))) ? Number(c.distance_m) : null,
        claimed_m: (c.claimed_m != null && isFinite(Number(c.claimed_m))) ? Number(c.claimed_m) : null,
        explanation: clip(str(c.explanation), 300)
      }
    };
    return {
      modality: 'text',
      kind: kind,
      label: prefix + labelBrief,
      confidence: testimonyConf(r),
      payload: payload
    };
  }

  /* 语句级兜底：result.status 为 contradicted/questionable 且没有同状态 claim 线索时生成 */
  function testimonyResultClue(r, st) {
    var kind = st === 'contradicted' ? 'testimony_contradiction' : 'testimony_questionable';
    var prefix = st === 'contradicted' ? '言景核验矛盾：' : '言景核验存疑：';
    var claims = Array.isArray(r.claims) ? r.claims : [];
    var bits = [], blockers = [], i, c;
    for (i = 0; i < claims.length; i++) {
      c = (claims[i] && typeof claims[i] === 'object') ? claims[i] : {};
      var cs = str(c.status).toLowerCase();
      if (cs === 'contradicted' || cs === 'questionable') {
        var b = briefFromClaim(c);
        if (b) bits.push(b);
        var bt = blockersText(c.blockers);
        if (bt) blockers.push(bt);
      }
    }
    var brief = bits.length ? bits.join('；') : str(r.text).replace(/\s+/g, ' ').trim();
    if (!brief) brief = '陈述与 3D 现场不一致';
    var labelBrief = clip(brief, 60);
    if (blockers.length) labelBrief += '｜遮挡：' + clip(blockers.join('、'), 24);
    var payload = {
      source: 'testimony',
      result_id: r.id != null ? r.id : null,
      speaker: str(r.speaker),
      result_status: str(r.status || st),
      status: st,
      text: clip(str(r.text), 400),
      claim_summary: clip(brief, 300),
      blockers: blockers.slice(0, 4)
    };
    return {
      modality: 'text',
      kind: kind,
      label: prefix + labelBrief,
      confidence: testimonyConf(r),
      payload: payload
    };
  }

  /* 从言景核验结果抽取：data = {results:[...]} 或 results 数组
   * 返回数组（附带 .skipped 计数：consistent/unverifiable/无效项） */
  function extractFromTestimony(data) {
    var out = [];
    out.skipped = 0;
    var results = null;
    if (Object.prototype.toString.call(data) === '[object Array]') results = data;
    else if (data && typeof data === 'object' && Object.prototype.toString.call(data.results) === '[object Array]') results = data.results;
    if (!results) return out;
    var i, j;
    for (i = 0; i < results.length; i++) {
      var r = results[i];
      if (!r || typeof r !== 'object') { out.skipped++; continue; }
      var claims = Object.prototype.toString.call(r.claims) === '[object Array]' ? r.claims : [];
      var gotContra = false, gotQuest = false;
      for (j = 0; j < claims.length; j++) {
        var c = (claims[j] && typeof claims[j] === 'object') ? claims[j] : {};
        var st = str(c.status).toLowerCase();
        if (st === 'contradicted' || st === 'questionable') {
          var cl = testimonyClaimClue(r, c);
          if (cl) {
            out.push(cl);
            if (st === 'contradicted') gotContra = true; else gotQuest = true;
          } else out.skipped++;
        } else {
          out.skipped++; /* consistent / unverifiable：不生成，避免噪声 */
        }
      }
      var rs = str(r.status).toLowerCase();
      if (rs === 'contradicted' && !gotContra) {
        out.push(testimonyResultClue(r, 'contradicted'));
      } else if (rs === 'questionable' && !gotQuest) {
        out.push(testimonyResultClue(r, 'questionable'));
      } else if (!claims.length && rs !== 'contradicted' && rs !== 'questionable') {
        out.skipped++;
      }
    }
    return out;
  }

  /* ================= 抽取规则 2：多模态融合（multimodal） ================= */

  /* 从冲突 a/b 文本推断模态：含 lip→lip、speech→speech、sign→sign、face→face、gesture→gesture，否则 manual */
  function conflictModality(a, b) {
    var s = (str(a) + ' ' + str(b)).toLowerCase();
    if (/\blip\b|唇/.test(s)) return 'lip';
    if (/\bspeech\b|语音|asr/.test(s)) return 'speech';
    if (/\bsign\b|手语/.test(s)) return 'sign';
    if (/\bface\b|表情|微表情/.test(s)) return 'face';
    if (/\bgesture\b|手势/.test(s)) return 'gesture';
    return 'manual';
  }

  function severityConf(sev) {
    var k = str(sev).trim().toLowerCase();
    if (Object.prototype.hasOwnProperty.call(SEVERITY_CONF, k)) return SEVERITY_CONF[k];
    return SEVERITY_CONF.medium; /* 未知严重度按 medium 处理 */
  }

  function extractFromMultimodal(data) {
    var out = [];
    out.skipped = 0;
    if (!data || typeof data !== 'object' || Object.prototype.toString.call(data) === '[object Array]') return out;
    var conflicts = Object.prototype.toString.call(data.conflicts) === '[object Array]' ? data.conflicts : [];
    var meanings = Object.prototype.toString.call(data.meanings) === '[object Array]' ? data.meanings : [];
    var i;
    for (i = 0; i < conflicts.length; i++) {
      var cf = conflicts[i];
      if (!cf || typeof cf !== 'object') { out.skipped++; continue; }
      var type = str(cf.type || 'other');
      var mod = conflictModality(cf.a, cf.b);
      var brief = str(cf.explanation).replace(/\s+/g, ' ').trim();
      if (!brief) brief = (str(cf.a) + ' ↔ ' + str(cf.b)).trim();
      if (!brief) brief = '跨模态信息不一致';
      out.push({
        modality: mod,
        kind: 'multimodal_conflict',
        label: '跨模态冲突（' + clip(type, 32) + '）：' + clip(brief, 60),
        confidence: severityConf(cf.severity),
        payload: {
          source: 'multimodal',
          conflict_type: type,
          severity: str(cf.severity || 'medium'),
          a: clip(str(cf.a), 300),
          b: clip(str(cf.b), 300),
          explanation: clip(str(cf.explanation), 400)
        }
      });
    }
    for (i = 0; i < meanings.length; i++) {
      var m = meanings[i];
      if (!m || typeof m !== 'object') { out.skipped++; continue; }
      if (str(m.kind).trim().toLowerCase() !== 'emergency') { out.skipped++; continue; }
      var text = str(m.text).replace(/\s+/g, ' ').trim() || '紧急语义表达';
      var conf = clamp01(num(m.confidence, 0.7));
      out.push({
        modality: 'manual',
        kind: 'emergency',
        label: '紧急求助：' + clip(text, 60),
        confidence: conf,
        payload: {
          source: 'multimodal',
          kind: 'emergency',
          text: clip(text, 300),
          evidence: Object.prototype.toString.call(m.evidence) === '[object Array]' ? m.evidence.slice(0, 8).map(function (x) { return clip(str(x), 120); }) : [],
          confidence: conf
        }
      });
    }
    return out;
  }

  /* ================= 抽取规则 3：事件数组（events） ================= */

  function eventLabel(type, it, mod) {
    var regionZh = REGION_LABEL[str(it.region).toLowerCase()] || str(it.region);
    var hasStr = it.strength != null && it.strength !== '' && isFinite(Number(it.strength));
    var strengthTxt = hasStr ? fmtNum(it.strength) : '';
    if (type === 'micro_expression_candidate') {
      var p1 = [];
      if (regionZh) p1.push(regionZh);
      if (strengthTxt) p1.push('强度' + strengthTxt);
      return '微表情候选' + (p1.length ? '（' + p1.join('，') + '）' : '');
    }
    if (type === 'silent_speech_candidate') {
      var p2 = [];
      if (regionZh) p2.push(regionZh);
      if (strengthTxt) p2.push('强度' + strengthTxt);
      return '静音说话候选' + (p2.length ? '（' + p2.join('，') + '）' : '');
    }
    if (type === 'lip' || type === 'lip_word') {
      var w = str(it.word || it.label || it.region).trim();
      return w ? ('唇语“' + clip(w, 40) + '”') : '唇语线索';
    }
    if (type === 'sign_word' || type === 'sign') {
      var w2 = str(it.word || it.label || it.region).trim();
      return w2 ? ('手语词：' + clip(w2, 40)) : '手语线索';
    }
    if (type === 'gesture') {
      var g = str(it.label || it.word || it.region).trim();
      var gz = GESTURE_LABEL[g.toLowerCase()] || g;
      return gz ? ('手势：' + clip(gz, 40)) : '手势线索';
    }
    if (type === 'speech_text' || type === 'speech') {
      var tx = str(it.label || it.text || it.word).trim();
      return tx ? ('语音：“' + clip(tx, 60) + '”') : '语音线索';
    }
    if (Object.prototype.hasOwnProperty.call(FACE_EVENT_LABEL, type)) {
      return FACE_EVENT_LABEL[type] + (strengthTxt ? '（强度' + strengthTxt + '）' : '');
    }
    if (type === 'face') {
      var tailF = str(it.label || it.word).trim();
      if (!tailF) tailF = regionZh;
      return '表情线索' + (tailF ? '（' + clip(tailF, 40) + (strengthTxt ? '，强度' + strengthTxt : '') + '）' : (strengthTxt ? '（强度' + strengthTxt + '）' : ''));
    }
    var tail = str(it.label || it.word || it.region).trim();
    if (!type) return tail ? clip(tail, 40) : '';
    return type + (tail ? '：' + clip(tail, 40) : '');
  }

  /* 从事件数组抽取：每项 {type|kind, modality?, label|word|region, confidence, t, strength?}
   * 只保留 confidence ≥ opts.minConfidence（默认 0.3）；缺失 confidence 按 0.5 并在 payload 标注 */
  function extractFromEvents(data, opts) {
    opts = opts || {};
    var out = [];
    out.skipped = 0;
    var minConf = num(opts.minConfidence, 0.3);
    if (minConf == null) minConf = 0.3;
    minConf = clamp01(minConf);
    var list = null;
    if (Object.prototype.toString.call(data) === '[object Array]') list = data;
    else if (data && typeof data === 'object') {
      if (Object.prototype.toString.call(data.events) === '[object Array]') list = data.events;
      else if (Object.prototype.toString.call(data.faceEvents) === '[object Array]') list = data.faceEvents;
    }
    if (!list) return out;
    var i;
    for (i = 0; i < list.length; i++) {
      var it = list[i];
      if (!it || typeof it !== 'object') { out.skipped++; continue; }
      var type = str(it.type || it.kind).trim().toLowerCase();
      var mod = '';
      if (type && Object.prototype.hasOwnProperty.call(EVENT_MODALITY, type)) mod = EVENT_MODALITY[type];
      else {
        var given = str(it.modality).trim().toLowerCase();
        if (MODALITIES.indexOf(given) >= 0) mod = given;
      }
      if (!mod) { out.skipped++; continue; } /* 无法映射模态：跳过 */
      var kind = str(it.type || it.kind || mod).trim() || mod;
      var hasConf = it.confidence != null && it.confidence !== '' && isFinite(Number(it.confidence));
      var conf = hasConf ? clamp01(Number(it.confidence)) : 0.5;
      if (conf < minConf) { out.skipped++; continue; }
      var label = eventLabel(type, it, mod);
      if (!label) { out.skipped++; continue; }
      var hasT = it.t != null && it.t !== '' && isFinite(Number(it.t));
      var payload = {
        source: 'events',
        type: kind,
        modality: mod,
        region: str(it.region),
        word: str(it.word),
        label: str(it.label),
        direction: str(it.direction),
        strength: (it.strength != null && it.strength !== '' && isFinite(Number(it.strength))) ? Number(it.strength) : null,
        t: hasT ? Number(it.t) : null,
        note: clip(str(it.note), 200)
      };
      if (!hasConf) payload.confidence_defaulted = true;
      out.push({
        modality: mod,
        kind: kind,
        label: label,
        confidence: conf,
        payload: payload
      });
    }
    return out;
  }

  /* ================= HTTP ================= */

  var panels = [];
  var lastCaseId = '';

  function apiBase() {
    return (typeof window !== 'undefined' && window.__xzApiBase) || 'http://127.0.0.1:8766';
  }

  /* 统一 POST JSON；返回 {ok:true, data, status} 或 {ok:false, message, status, notFound, network} */
  async function postJson(path, payload) {
    if (typeof fetch !== 'function') {
      return { ok: false, network: true, message: '当前环境无 fetch，无法请求 ' + path };
    }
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

  function explainError(path, res) {
    res = res || {};
    var msg = str(res.message || res.error || '未知错误');
    if (res.notFound) {
      return '接口 ' + path + ' 不可用（HTTP ' + (res.status || 404) + '）：后端可能尚未接入「询问线索」路由（POST /clues/add|list），请确认 xz_clues.c 已接入并重启后端。';
    }
    if (res.network) {
      return msg + '（请确认后端服务已启动：' + apiBase() + '）';
    }
    return msg;
  }

  async function listClues(opts) {
    var o = {};
    opts = (opts && typeof opts === 'object') ? opts : {};
    for (var k in opts) if (Object.prototype.hasOwnProperty.call(opts, k)) o[k] = opts[k];
    var cid = str(o.case_id || o.caseId || lastCaseId).trim();
    if (!cid) return { ok: false, message: '缺少 case_id（可先 attachCaseDetail 或传入 case_id）' };
    o.case_id = cid;
    if (o.caseId) delete o.caseId;
    return await postJson('/clues/list', o);
  }

  /* ================= 采集主流程 ================= */

  var EXTRACTORS = {
    testimony: extractFromTestimony,
    multimodal: extractFromMultimodal,
    events: extractFromEvents
  };

  async function ingest(source, data, opts) {
    opts = (opts && typeof opts === 'object') ? opts : {};
    var src = str(source).trim().toLowerCase();
    var out = {
      ok: true, source: src, case_id: '', added: 0, deduped: 0, skipped: 0,
      errors: [], clues: []
    };
    if (!Object.prototype.hasOwnProperty.call(EXTRACTORS, src)) {
      out.ok = false;
      out.errors.push('未知来源：' + src + '（允许：' + SOURCES.join('|') + '）');
      return out;
    }
    var cid = str(opts.case_id || opts.caseId || (data && typeof data === 'object' && Object.prototype.toString.call(data) !== '[object Array]' ? data.case_id : '') || lastCaseId).trim();
    if (!cid) {
      out.ok = false;
      out.errors.push('缺少 case_id：请传入 opts.case_id，或先调用 attachCaseDetail(box, caseId)');
      return out;
    }
    out.case_id = cid;

    var rawList;
    try {
      rawList = src === 'events' ? extractFromEvents(data, opts) : EXTRACTORS[src](data);
    } catch (e) {
      out.ok = false;
      out.errors.push('抽取失败：' + (e && e.message ? e.message : String(e)));
      return out;
    }
    if (!rawList) rawList = [];
    out.skipped += (rawList.skipped || 0);

    /* 每次最多处理 opts.max（默认 30）条，超出计 skipped */
    var max = num(opts.max, 30);
    if (max == null || max < 0) max = 30;
    max = Math.floor(max);
    if (rawList.length > max) {
      out.skipped += (rawList.length - max);
      rawList = rawList.slice(0, max);
    }

    var built = [], i;
    for (i = 0; i < rawList.length; i++) {
      var cl = buildClue(src, cid, rawList[i], { noDedup: !!opts.noDedup });
      if (!cl) {
        out.errors.push('第 ' + (i + 1) + ' 条线索无效（modality 非法或 label 为空），已跳过');
        out.skipped++;
        continue;
      }
      built.push(cl);
    }

    if (opts.dryRun) {
      out.dryRun = true;
      out.would_add = built.length;
      out.clues = built;
      out.ok = out.errors.length === 0;
      return out;
    }

    for (i = 0; i < built.length; i++) {
      var sent = built[i];
      var r = await postJson('/clues/add', sent);
      if (r && r.ok) {
        var d = (r.data && typeof r.data === 'object') ? r.data : {};
        var srvClue = (d.clue && typeof d.clue === 'object') ? d.clue : null;
        if (d.dedup) out.deduped++; else out.added++;
        out.clues.push({
          clue_uid: sent.clue_uid || (srvClue && srvClue.clue_uid) || '',
          modality: sent.modality,
          kind: sent.kind,
          label: sent.label,
          confidence: sent.confidence,
          dedup: !!d.dedup,
          id: srvClue && srvClue.id != null ? srvClue.id : null
        });
      } else {
        out.errors.push((r && r.message) ? r.message : '写入失败（未知错误）');
      }
    }
    out.ok = out.errors.length === 0;
    return out;
  }

  /* ================= 输入解析 ================= */

  function parseInput(source, text) {
    var src = str(source).trim().toLowerCase();
    var s = str(text).trim();
    if (!s) return { ok: false, message: '请先粘贴 ' + (SOURCE_LABEL[src] || '') + ' JSON' };
    var obj;
    try { obj = JSON.parse(s); }
    catch (e) { return { ok: false, message: 'JSON 解析失败：' + (e && e.message ? e.message : String(e)) }; }
    if (src === 'testimony') {
      if (Object.prototype.toString.call(obj) === '[object Array]') {
        return { ok: true, data: obj };
      }
      if (obj && typeof obj === 'object' && Object.prototype.toString.call(obj.results) === '[object Array]') {
        return { ok: true, data: obj };
      }
      return { ok: false, message: '言景核验结果需为 {results:[...]} 或 results 数组' };
    }
    if (src === 'multimodal') {
      if (!obj || typeof obj !== 'object' || Object.prototype.toString.call(obj) === '[object Array]') {
        return { ok: false, message: '多模态融合结果需为 JSON 对象（{conflicts:[...], meanings:[...]}）' };
      }
      if (Object.prototype.toString.call(obj.conflicts) !== '[object Array]' && Object.prototype.toString.call(obj.meanings) !== '[object Array]') {
        return { ok: false, message: '多模态融合结果缺少 conflicts 或 meanings 数组' };
      }
      return { ok: true, data: obj };
    }
    if (src === 'events') {
      if (Object.prototype.toString.call(obj) === '[object Array]') return { ok: true, data: obj };
      if (obj && typeof obj === 'object' && Object.prototype.toString.call(obj.events) === '[object Array]') return { ok: true, data: obj };
      if (obj && typeof obj === 'object' && Object.prototype.toString.call(obj.faceEvents) === '[object Array]') return { ok: true, data: obj };
      return { ok: false, message: '事件来源需为事件数组 [...]、{events:[...]} 或 {faceEvents:[...]}' };
    }
    return { ok: false, message: '未知来源：' + src };
  }

  /* ================= 面板 ================= */

  function injectStyle() {
    if (injected) return;
    if (typeof document === 'undefined') return;
    if (document.getElementById && document.getElementById(STYLE_ID)) { injected = true; return; }
    var s = document.createElement('style');
    s.id = STYLE_ID;
    s.textContent = [
      '.acl-root{margin:6px 0 4px;border:1px solid rgba(139,92,246,.35);border-radius:14px;background:linear-gradient(180deg,rgba(255,255,255,.98),rgba(249,248,253,.97));padding:12px 14px;display:flex;flex-direction:column;gap:9px;color:#1b2436;font-size:12px;line-height:1.55;box-sizing:border-box}',
      '.acl-root *{box-sizing:border-box}',
      '.acl-head{display:flex;align-items:center;gap:8px;flex-wrap:wrap}',
      '.acl-title{font-size:14px;font-weight:700}',
      '.acl-sub{font-size:10.5px;color:#7a879f}',
      '.acl-desc{font-size:11px;color:#44506a;background:rgba(139,92,246,.06);border:1px solid rgba(139,92,246,.22);border-radius:9px;padding:6px 9px;word-break:break-word}',
      '.acl-hint{font-size:10px;color:#7a879f;line-height:1.5;border:1px dashed rgba(139,92,246,.35);border-radius:8px;padding:4px 8px;background:rgba(139,92,246,.04);word-break:break-word}',
      '.acl-row{display:flex;align-items:center;gap:6px;flex-wrap:wrap}',
      '.acl-select,.acl-input{border:1px solid rgba(23,38,74,.14);border-radius:8px;padding:4px 8px;font-size:11px;font-family:inherit;color:#1b2436;background:#fff;outline:none}',
      '.acl-select:focus,.acl-input:focus{border-color:rgba(139,92,246,.7);box-shadow:0 0 0 2px rgba(139,92,246,.12)}',
      '.acl-input{height:26px}',
      '.acl-textarea{width:100%;min-height:74px;resize:vertical;border:1px solid rgba(23,38,74,.14);border-radius:9px;padding:6px 8px;font-size:11px;font-family:Consolas,Menlo,monospace;color:#1b2436;background:#fff;outline:none;line-height:1.5}',
      '.acl-textarea:focus{border-color:rgba(139,92,246,.7);box-shadow:0 0 0 2px rgba(139,92,246,.12)}',
      '.acl-btn{height:28px;font-size:11px;padding:0 10px;border-radius:8px;border:1px solid rgba(23,38,74,.12);background:#fff;color:#1b2436;cursor:pointer;font-family:inherit;white-space:nowrap}',
      '.acl-btn:hover{border-color:rgba(139,92,246,.6);color:#5b21b6;background:rgba(139,92,246,.06)}',
      '.acl-btn:disabled{opacity:.55;cursor:not-allowed}',
      '.acl-btn.primary{background:linear-gradient(120deg,#7c3aed,#8b5cf6);border-color:transparent;color:#fff;font-weight:700}',
      '.acl-status{font-size:11px;color:#4a5670;white-space:pre-wrap}',
      '.acl-status.err{color:#a32857}.acl-status.ok{color:#1e7d4f}',
      '.acl-errbox{font-size:11px;color:#a32857;background:rgba(255,93,162,.08);border:1px solid rgba(255,93,162,.35);border-radius:8px;padding:5px 8px;word-break:break-word;white-space:pre-wrap}',
      '.acl-badges{display:flex;gap:6px;flex-wrap:wrap;align-items:center}',
      '.acl-badge{font-size:10px;font-weight:700;padding:1px 8px;border-radius:8px;border:1px solid rgba(23,38,74,.12);background:#fff;color:#44506a}',
      '.acl-badge.added{background:rgba(34,197,94,.14);border-color:rgba(34,197,94,.45);color:#166534}',
      '.acl-badge.deduped{background:rgba(56,189,248,.14);border-color:rgba(56,189,248,.42);color:#0b6a8a}',
      '.acl-badge.skipped{background:rgba(148,163,184,.18);border-color:rgba(148,163,184,.42);color:#475569}',
      '.acl-badge.errors{background:rgba(248,113,113,.15);border-color:rgba(248,113,113,.45);color:#b91c1c}',
      '.acl-badge.would{background:rgba(139,92,246,.14);border-color:rgba(139,92,246,.42);color:#5b21b6}',
      '.acl-list{display:flex;flex-direction:column;gap:5px}',
      '.acl-item{border:1px solid rgba(23,38,74,.08);border-left:3px solid #94a3b8;border-radius:9px;background:#fff;padding:5px 8px;display:flex;flex-direction:column;gap:2px}',
      '.acl-item.mod-speech{border-left-color:#0ea5e9}',
      '.acl-item.mod-sign{border-left-color:#8b5cf6}',
      '.acl-item.mod-gesture{border-left-color:#f59e0b}',
      '.acl-item.mod-lip{border-left-color:#ec4899}',
      '.acl-item.mod-face{border-left-color:#ef4444}',
      '.acl-item.mod-text{border-left-color:#14b8a6}',
      '.acl-item.mod-manual{border-left-color:#64748b}',
      '.acl-item.dedup{opacity:.72}',
      '.acl-item-top{display:flex;align-items:center;gap:5px;flex-wrap:wrap}',
      '.acl-time{font-size:10px;color:#5c6880;font-family:Consolas,monospace}',
      '.acl-mod{font-size:9.5px;font-weight:700;padding:1px 7px;border-radius:7px;border:1px solid rgba(23,38,74,.12);background:rgba(23,38,74,.05);color:#44506a}',
      '.acl-mod.speech{background:rgba(56,189,248,.14);border-color:rgba(56,189,248,.4);color:#0b6a8a}',
      '.acl-mod.sign{background:rgba(139,92,246,.14);border-color:rgba(139,92,246,.4);color:#5b21b6}',
      '.acl-mod.gesture{background:rgba(245,158,11,.16);border-color:rgba(245,158,11,.45);color:#8a6415}',
      '.acl-mod.lip{background:rgba(236,72,153,.13);border-color:rgba(236,72,153,.4);color:#a32857}',
      '.acl-mod.face{background:rgba(239,68,68,.12);border-color:rgba(239,68,68,.4);color:#b91c1c}',
      '.acl-mod.text{background:rgba(20,184,166,.13);border-color:rgba(20,184,166,.4);color:#0f766e}',
      '.acl-mod.manual{background:rgba(100,116,139,.14);border-color:rgba(100,116,139,.4);color:#475569}',
      '.acl-kind{font-size:10px;color:#5c6880;font-family:Consolas,monospace}',
      '.acl-conf{font-size:10px;color:#0b6a8a}',
      '.acl-uid{font-size:9.5px;color:#8b96ab;font-family:Consolas,monospace}',
      '.acl-label{font-size:11.5px;font-weight:700;word-break:break-word}',
      '.acl-empty{font-size:11px;color:#8b96ab;padding:3px 2px}',
      '.acl-sec-h{font-size:11px;font-weight:700;color:#44506a}',
      '@media(max-width:760px){.acl-row{gap:4px}}'
    ].join('\n');
    if (document.head || document.documentElement) (document.head || document.documentElement).appendChild(s);
    injected = true;
  }

  function el(tag, cls, text) {
    var e = document.createElement(tag);
    if (cls) e.className = cls;
    if (text != null) e.textContent = String(text);
    return e;
  }
  function clear(n) { while (n && n.firstChild) n.removeChild(n.firstChild); }

  function modalityLabel(m) {
    var k = str(m).toLowerCase();
    return MODALITY_LABEL[k] || (k || '未知');
  }
  function formatTime(s) {
    s = str(s);
    if (!s) return '—';
    return s.replace('T', ' ').replace(/Z$/, '').slice(0, 19);
  }
  function formatConfidence(v) {
    var n = Number(v);
    if (!isFinite(n)) return '';
    return Math.round(clamp01(n) * 100) + '%';
  }

  function attachCaseDetail(box, caseId) {
    if (!box || !caseId) return null;
    injectStyle();
    var cid = String(caseId);
    lastCaseId = cid;

    /* 幂等：已挂载则复用；切换案件时更新 caseId 并重置 */
    var existing = (typeof box.querySelector === 'function') ? box.querySelector('.acl-root') : null;
    if (existing && existing.__xzAutoClue && existing.__xzAutoClue.st) {
      var old = existing.__xzAutoClue;
      if (String(old.st.caseId) !== cid) {
        old.st.caseId = cid;
        try { if (existing.setAttribute) existing.setAttribute('data-case', cid); } catch (e0) {}
        if (typeof old.resetForCase === 'function') old.resetForCase();
      }
      return existing;
    }

    var root = el('div', 'acl-root');
    if (root.setAttribute) root.setAttribute('data-case', cid);
    var st = {
      disposed: false, caseId: cid, busy: false, loadingRecent: false,
      lastResult: null
    };
    var panelEntry = { caseId: cid, disposed: false, reload: function () { return reloadRecent(true); } };
    panels.push(panelEntry);

    /* 头部 */
    var head = el('div', 'acl-head');
    head.appendChild(el('b', 'acl-title', '多模态线索自动采集'));
    head.appendChild(el('span', 'acl-sub', '规则抽取 · clue_uid 幂等去重 · 写入询问线索时间线'));
    root.appendChild(head);

    root.appendChild(el('div', 'acl-desc',
      '从言景核验 / 多模态融合 / 手势·手语·表情·唇语 结果自动抽取线索并幂等入库（重复采集不重复写入）。规则仅抽取结构化字段，不做语义臆测；线索仅作辅助，须人工复核。'));
    root.appendChild(el('div', 'acl-hint',
      '外部模块调用：window.XZAutoClue.ingest("events", events)（自动使用当前案件）；' +
      '或 ingest("testimony", verifyResult) / ingest("multimodal", fusionResult)；' +
      '也可在下方选择来源并粘贴结果 JSON。'));

    /* 来源选择 */
    var srcRow = el('div', 'acl-row');
    srcRow.appendChild(el('span', 'acl-sub', '来源'));
    var selSource = document.createElement('select');
    selSource.className = 'acl-select';
    for (var si = 0; si < SOURCES.length; si++) {
      var so = document.createElement('option');
      so.value = SOURCES[si];
      so.textContent = SOURCE_LABEL[SOURCES[si]] + '（' + SOURCES[si] + '）';
      selSource.appendChild(so);
    }
    selSource.value = 'testimony';
    srcRow.appendChild(selSource);
    srcRow.appendChild(el('span', 'acl-sub', 'events 最低置信度'));
    var minConfInput = document.createElement('input');
    minConfInput.className = 'acl-input';
    minConfInput.type = 'number';
    minConfInput.min = '0'; minConfInput.max = '1'; minConfInput.step = '0.05';
    minConfInput.value = '0.3';
    minConfInput.style.width = '64px';
    srcRow.appendChild(minConfInput);
    root.appendChild(srcRow);

    /* JSON 输入 */
    var jsonArea = document.createElement('textarea');
    jsonArea.className = 'acl-textarea';
    jsonArea.rows = 4;
    jsonArea.spellcheck = false;
    jsonArea.placeholder = PLACEHOLDERS.testimony;
    root.appendChild(jsonArea);

    /* 操作按钮 */
    var actions = el('div', 'acl-row');
    var btnPreview = el('button', 'acl-btn', '预览抽取');
    btnPreview.type = 'button';
    btnPreview.title = 'dryRun：只展示将抽取的线索，不写入后端';
    var btnIngest = el('button', 'acl-btn primary', '采集入库');
    btnIngest.type = 'button';
    btnIngest.title = '调用 /clues/add 幂等写入询问线索时间线';
    var btnRecent = el('button', 'acl-btn', '刷新最近线索');
    btnRecent.type = 'button';
    actions.appendChild(btnPreview);
    actions.appendChild(btnIngest);
    actions.appendChild(btnRecent);
    root.appendChild(actions);

    /* 状态与错误 */
    var statusLine = el('div', 'acl-status', '就绪：选择来源并粘贴结果 JSON，或由外部模块调用 ingest。');
    var errBox = el('div', 'acl-errbox');
    errBox.hidden = true;
    root.appendChild(statusLine);
    root.appendChild(errBox);

    /* 结果摘要徽章 */
    var badgeBox = el('div', 'acl-badges');
    root.appendChild(badgeBox);

    /* 预览/采集结果列表 */
    var resultHead = el('div', 'acl-sec-h', '抽取结果');
    root.appendChild(resultHead);
    var resultList = el('div', 'acl-list');
    resultList.appendChild(el('div', 'acl-empty', '尚未抽取。'));
    root.appendChild(resultList);

    /* 最近线索 */
    var recentHead = el('div', 'acl-sec-h', '最近线索（本案件最新 20 条）');
    root.appendChild(recentHead);
    var recentList = el('div', 'acl-list');
    recentList.appendChild(el('div', 'acl-empty', '尚未加载。'));
    root.appendChild(recentList);

    function setStatus(msg, cls) {
      statusLine.textContent = msg || '';
      statusLine.className = 'acl-status' + (cls ? ' ' + cls : '');
    }
    function showError(msg) {
      if (!msg) { errBox.hidden = true; errBox.textContent = ''; return; }
      errBox.hidden = false;
      errBox.textContent = String(msg);
    }
    function updatePlaceholder() {
      var s = selSource.value;
      jsonArea.placeholder = PLACEHOLDERS[s] || '';
    }
    function minConfVal() {
      var n = Number(minConfInput.value);
      if (!isFinite(n)) return 0.3;
      return clamp01(n);
    }

    function addBadge(cls, text) {
      var b = el('span', 'acl-badge ' + cls);
      b.textContent = String(text);
      badgeBox.appendChild(b);
    }
    function renderBadges(res, isPreview) {
      clear(badgeBox);
      if (!res) return;
      if (isPreview) {
        addBadge('would', '将添加 ' + str(res.would_add != null ? res.would_add : res.clues.length));
      } else {
        addBadge('added', '新增 ' + str(res.added || 0));
        addBadge('deduped', '去重 ' + str(res.deduped || 0));
      }
      addBadge('skipped', '跳过 ' + str(res.skipped || 0));
      addBadge('errors', '错误 ' + str((res.errors || []).length));
    }

    function renderClueItems(container, list, isPreview) {
      clear(container);
      list = Array.isArray(list) ? list : [];
      if (!list.length) {
        container.appendChild(el('div', 'acl-empty', isPreview ? '没有可抽取的线索（可能全部被过滤或为一致/待核实项）。' : '没有写入任何线索。'));
        return;
      }
      for (var i = 0; i < list.length; i++) {
        var c = list[i] || {};
        var mod = str(c.modality).toLowerCase();
        var item = el('div', 'acl-item mod-' + (MODALITY_LABEL[mod] ? mod : 'manual') + (c.dedup ? ' dedup' : ''));
        var top = el('div', 'acl-item-top');
        top.appendChild(el('span', 'acl-mod ' + (MODALITY_LABEL[mod] ? mod : 'manual'), modalityLabel(mod)));
        top.appendChild(el('span', 'acl-kind', str(c.kind)));
        top.appendChild(el('span', 'acl-conf', '置信度 ' + formatConfidence(c.confidence)));
        if (!isPreview && c.dedup) top.appendChild(el('span', 'acl-badge deduped', '已去重'));
        if (!isPreview && !c.dedup && c.id != null) top.appendChild(el('span', 'acl-uid', '#' + str(c.id)));
        item.appendChild(top);
        item.appendChild(el('div', 'acl-label', c.label || '（无标签）'));
        if (c.clue_uid) item.appendChild(el('div', 'acl-uid', 'uid: ' + str(c.clue_uid)));
        container.appendChild(item);
      }
    }

    function renderRecentItems(clues) {
      clear(recentList);
      clues = Array.isArray(clues) ? clues : [];
      if (!clues.length) {
        recentList.appendChild(el('div', 'acl-empty', '本案件暂无线索。'));
        return;
      }
      /* 最新在前：按 ts、id 降序 */
      clues = clues.slice().sort(function (a, b) {
        var ta = str(a && a.ts), tb = str(b && b.ts);
        if (ta < tb) return 1;
        if (ta > tb) return -1;
        return (Number(b && b.id) || 0) - (Number(a && a.id) || 0);
      }).slice(0, 20);
      for (var i = 0; i < clues.length; i++) {
        var c = clues[i] || {};
        var mod = str(c.modality).toLowerCase();
        var item = el('div', 'acl-item mod-' + (MODALITY_LABEL[mod] ? mod : 'manual'));
        var top = el('div', 'acl-item-top');
        top.appendChild(el('span', 'acl-time', formatTime(c.ts)));
        top.appendChild(el('span', 'acl-mod ' + (MODALITY_LABEL[mod] ? mod : 'manual'), modalityLabel(mod)));
        top.appendChild(el('span', 'acl-kind', str(c.kind)));
        top.appendChild(el('span', 'acl-conf', '置信度 ' + formatConfidence(c.confidence)));
        if (c.source) top.appendChild(el('span', 'acl-uid', str(c.source)));
        item.appendChild(top);
        item.appendChild(el('div', 'acl-label', c.label || '（无标签）'));
        recentList.appendChild(item);
      }
    }

    async function reloadRecent(keepStatus) {
      if (st.disposed || st.loadingRecent) return;
      st.loadingRecent = true;
      var reqCase = String(st.caseId);
      var res = await listClues({ case_id: st.caseId, limit: 20, order: 'desc' });
      if (st.disposed) return;
      st.loadingRecent = false;
      if (String(st.caseId) !== reqCase) return;
      if (!res || !res.ok) {
        clear(recentList);
        recentList.appendChild(el('div', 'acl-empty', '加载最近线索失败：' + explainError('/clues/list', res)));
        if (!keepStatus) setStatus('加载最近线索失败：' + explainError('/clues/list', res), 'err');
        return;
      }
      var data = (res.data && typeof res.data === 'object') ? res.data : {};
      renderRecentItems(Array.isArray(data.clues) ? data.clues : []);
      if (!keepStatus) {
        setStatus('已加载最近线索（' + (Array.isArray(data.clues) ? data.clues.length : 0) + ' 条）。', 'ok');
      }
    }

    function readInput() {
      var src = selSource.value;
      var parsed = parseInput(src, jsonArea.value);
      if (!parsed.ok) {
        showError('输入解析失败：' + parsed.message);
        setStatus('输入解析失败：' + parsed.message, 'err');
        return null;
      }
      return { source: src, data: parsed.data };
    }

    async function doPreview() {
      if (st.busy || st.disposed) return;
      showError('');
      var inp = readInput();
      if (!inp) return;
      st.busy = true;
      btnPreview.disabled = true; btnIngest.disabled = true;
      setStatus('正在预览抽取（不写入后端）…', '');
      var res = await ingest(inp.source, inp.data, { case_id: st.caseId, dryRun: true, minConfidence: minConfVal() });
      if (st.disposed) return;
      st.busy = false;
      btnPreview.disabled = false; btnIngest.disabled = false;
      st.lastResult = res;
      renderBadges(res, true);
      renderClueItems(resultList, res.clues || [], true);
      if (res.errors && res.errors.length) showError('预览发现问题：\n' + res.errors.join('\n'));
      setStatus((res.errors && res.errors.length) ? ('预览完成，但有 ' + res.errors.length + ' 个错误；将添加 ' + str(res.would_add || 0) + ' 条，跳过 ' + str(res.skipped || 0) + ' 条。')
        : ('预览完成：将添加 ' + str(res.would_add || 0) + ' 条线索，跳过 ' + str(res.skipped || 0) + ' 条（未写入后端）。'), (res.errors && res.errors.length) ? 'err' : 'ok');
    }

    async function doIngest() {
      if (st.busy || st.disposed) return;
      showError('');
      var inp = readInput();
      if (!inp) return;
      st.busy = true;
      btnPreview.disabled = true; btnIngest.disabled = true;
      setStatus('正在调用 /clues/add 采集入库…', '');
      var res = await ingest(inp.source, inp.data, { case_id: st.caseId, minConfidence: minConfVal() });
      if (st.disposed) return;
      st.busy = false;
      btnPreview.disabled = false; btnIngest.disabled = false;
      st.lastResult = res;
      renderBadges(res, false);
      renderClueItems(resultList, res.clues || [], false);
      if (res.errors && res.errors.length) {
        showError('采集失败 ' + res.errors.length + ' 项：\n' + res.errors.join('\n'));
      }
      setStatus('采集完成：新增 ' + str(res.added || 0) + ' · 去重 ' + str(res.deduped || 0) + ' · 跳过 ' + str(res.skipped || 0) + ' · 错误 ' + str((res.errors || []).length) + '。',
        (res.errors && res.errors.length) ? 'err' : 'ok');
      reloadRecent(true);
    }

    function resetForCase() {
      st.lastResult = null;
      clear(badgeBox);
      clear(resultList);
      resultList.appendChild(el('div', 'acl-empty', '已切换案件，等待抽取。'));
      clear(recentList);
      recentList.appendChild(el('div', 'acl-empty', '已切换案件，正在加载最近线索…'));
      showError('');
      setStatus('已切换案件（' + clip(st.caseId, 24) + '），就绪。', '');
      reloadRecent(true);
    }

    selSource.onchange = updatePlaceholder;
    btnPreview.onclick = function () { doPreview(); };
    btnIngest.onclick = function () { doIngest(); };
    btnRecent.onclick = function () { reloadRecent(false); };

    root.__xzAutoClue = { st: st, resetForCase: resetForCase, reload: function () { return reloadRecent(true); } };
    box.appendChild(root);
    if (typeof xregisterDetailCleanup === 'function') {
      xregisterDetailCleanup(function () {
        st.disposed = true;
        panelEntry.disposed = true;
      });
    }
    reloadRecent(true);
    return root;
  }

  var api = {
    ingest: ingest,
    attachCaseDetail: attachCaseDetail,
    listClues: listClues,
    state: function () { return { stylesInjected: injected, panels: panels.length, lastCaseId: lastCaseId }; },
    /* 纯逻辑（供 Node 自测与其它脚本复用） */
    _core: {
      MODALITIES: MODALITIES,
      MODALITY_LABEL: MODALITY_LABEL,
      SOURCES: SOURCES,
      PLACEHOLDERS: PLACEHOLDERS,
      SEVERITY_CONF: SEVERITY_CONF,
      extractFromTestimony: extractFromTestimony,
      extractFromMultimodal: extractFromMultimodal,
      extractFromEvents: extractFromEvents,
      buildClue: buildClue,
      stableUid: stableUid,
      fitPayload: fitPayload,
      clipUtf8: clipUtf8,
      utf8Len: utf8Len,
      conflictModality: conflictModality,
      severityConf: severityConf,
      eventLabel: eventLabel,
      parseInput: parseInput,
      modalityLabel: modalityLabel,
      formatTime: formatTime,
      formatConfidence: formatConfidence,
      explainError: explainError,
      _setLastCaseForTest: function (cid) { lastCaseId = str(cid); }
    }
  };
  if (typeof window !== 'undefined') window.XZAutoClue = api;
  if (typeof module !== 'undefined' && module.exports) module.exports = api;
})();
