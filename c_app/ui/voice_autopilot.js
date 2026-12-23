/* voice_autopilot.js - 犀照「全局语音助手 Auto-Pilot」前端面板（第 29 轮方向 C）
 * 一句话（文字或全双工实时语音）→ 大模型意图规划 → Auto-Pilot 多步编排/查询 → 文字 + 全双工实时语音播报。
 * 挂载：案件详情 → window.XZVoiceAuto.attachCaseDetail(box, caseId)（幂等）
 * 接口（R29-A 后端约定，主线程后续集成至犀照后端）：
 *   POST {base}/autopilot/plan  请求 {text, case_id?}
 *        → {ok:true, tool:"autopilot_plan", text, case_id, steps:[{step,capability,label,args,reason}],
 *           summary, warnings[], requires_human_review}
 *   POST {base}/autopilot/run   请求 {text?, case_id?, steps?（来自 plan）, actor?}
 *        → {ok:true, tool:"autopilot_run", text, case_id,
 *           steps:[{step,capability,label,status:"ok|error",elapsed_ms,result_excerpt,error_code,citations[]}],
 *           overall:"ok|partial|error", report, highlights[], next_actions[],
 *           ai_summary_used, audited, warnings[], requires_human_review}
 *   错误统一 {ok:false, code, message}，前端如实显示，绝不伪造成功。
 * 规划失败策略（写清）：plan() 本身不做任何静默降级——/autopilot/plan 404/405 或失败时如实返回错误并在界面提示；
 *   面板的「执行」按钮在无规划步骤时直接调用 /autopilot/run（仅带 text/case_id，不带 steps），
 *   由后端自行规划（契约允许）；若该接口也不存在则如实显示错误，不假装成功。
 * 语音：文字播报一律走 window.XZDuplexVoice.speak（豆包全双工实时语音，非 TTS）；
 *   语音提问走 window.XZDuplexVoice.start/stop 全双工实时会话，字幕读取 voice.js 的实时文本缓冲
 *   （cUserBuf/cAsstBuf）与 #chatScroll 中新增的用户消息作为最终转写，自动填入输入框。
 *   全双工模块未加载时明确提示，绝不使用任何系统语音合成，也不假装播报成功。
 * 安全：所有后端/用户文本一律 textContent 渲染，不拼接 HTML（防 XSS）；ES5 / IIFE。
 * 对外接口（window.XZVoiceAuto）：
 *   attachCaseDetail(box, caseId, opts?)  案件详情 intel 卡片挂载（幂等）
 *   plan(payload, opts?)                  POST /autopilot/plan → 规范化 Promise<结果>
 *   run(payload, opts?)                   POST /autopilot/run  → 规范化 Promise<结果>
 *   speakText(text, opts?)                XZDuplexVoice.speak 全双工语音播报
 *   stop()                                结束全双工实时会话（若活跃）
 *   state()                               面板/会话状态快照
 *   _core                                 纯逻辑（normalizePlan / normalizeRun / buildMarkdown / buildSpeakText 等）
 *   opts 可注入 { fetchImpl, voice, baseUrl } 便于 Node 测试。
 */
(function () {
  'use strict';
  var G = (typeof window !== 'undefined') ? window : (typeof globalThis !== 'undefined' ? globalThis : {});
  if (G.XZVoiceAuto && G.XZVoiceAuto.attachCaseDetail) return;

  var STYLE_ID = 'xzVoiceAutoStyle';
  var injected = false;
  var EXAMPLE_TEXT = '帮我做期限督办、重建质检和案件终检';
  var MAX_STEPS = 32;
  var MAX_CITATIONS = 60;
  var MAX_SPEAK_LEN = 360;
  var MAX_WARNINGS = 20;
  var REVIEW_LINE = '本结果由 AI 辅助编排并基于本案真实数据执行，仅作办案辅助，须办案人员人工复核';
  var VOICE_UNAVAILABLE_MSG = '全双工语音模块未加载，无法语音播报';
  var TYPE_LABEL = {
    case: '案件', evidence: '证据', document: '文书', deadline: '期限', world: '现场世界',
    annotation: '现场锚点', clue: '线索', issue: '问题', memory: '记忆', conflict: '矛盾',
    person: '人员', property: '财物', event: '事件', finding: '巡检发现', report: '询问报告'
  };

  /* ---------- 小工具 ---------- */
  function isArr(v) { return Object.prototype.toString.call(v) === '[object Array]'; }
  function str(v) { return v == null ? '' : String(v); }
  function trim(s) { return str(s).replace(/^\s+|\s+$/g, ''); }
  function clip(s, n) { s = str(s); return s.length > n ? s.slice(0, n) + '…' : s; }
  function errMsg(e) { return (e && e.message) ? String(e.message) : String(e); }
  function apiBase() { return G.__xzApiBase || 'http://127.0.0.1:8766'; }
  function getFetch(opts) {
    if (opts && typeof opts.fetchImpl === 'function') return opts.fetchImpl;
    try { if (G && typeof G.fetch === 'function') return G.fetch; } catch (e0) {}
    try { if (typeof fetch === 'function') return fetch; } catch (e1) {}
    return null;
  }
  function getVoice(opts) {
    if (opts && opts.voice !== undefined) return opts.voice;
    try { return G.XZDuplexVoice || null; } catch (e0) { return null; }
  }
  function voiceAvailable(v) {
    return !!(v && typeof v.speak === 'function');
  }
  function voiceCanStart(v) {
    return !!(v && typeof v.speak === 'function' && typeof v.start === 'function');
  }
  function isVoiceActive(v) {
    try { return !!(v && typeof v.isActive === 'function' && v.isActive()); } catch (e0) { return false; }
  }
  /* 读取 voice.js 顶层 let 实时文本缓冲（经典脚本共享全局词法环境；读不到返回 ok:false，绝不编造） */
  function readVoiceBufs() {
    try {
      if (typeof cUserBuf !== 'undefined' && typeof cAsstBuf !== 'undefined') {
        return { ok: true, user: str(cUserBuf), asst: str(cAsstBuf) };
      }
    } catch (e0) {}
    return { ok: false, user: '', asst: '' };
  }
  /* 读取页面对话区最后一条用户消息文本（voice.js 在用户语音 final 时 appendMsg('user', text)） */
  function readLastUserChat() {
    try {
      var doc = G.document;
      if (!doc || typeof doc.getElementById !== 'function') return '';
      var box = doc.getElementById('chatScroll');
      if (!box || typeof box.querySelectorAll !== 'function') return '';
      var nodes = box.querySelectorAll('.msg.user .bubble');
      if (!nodes || !nodes.length) return '';
      var t = str(nodes[nodes.length - 1].textContent);
      return trim(t);
    } catch (e0) { return ''; }
  }
  function typeLabel(t) { var k = str(t); return TYPE_LABEL[k] ? TYPE_LABEL[k] : (k || '条目'); }

  /* ================================================================== */
  /* 纯逻辑（_core）                                                      */
  /* ================================================================== */

  function stringArr(raw, maxN) {
    var out = [];
    if (!isArr(raw)) return out;
    for (var i = 0; i < raw.length; i++) {
      var s = trim(typeof raw[i] === 'string' ? raw[i] : str(raw[i]));
      if (!s) continue;
      out.push(s);
      if (maxN && out.length >= maxN) break;
    }
    return out;
  }

  function normalizeCitation(c) {
    return {
      ref_id: trim(c.ref_id),
      type: trim(c.type) || 'item',
      title: trim(c.title) || trim(c.ref_id),
      snippet: str(c.snippet)
    };
  }

  /* citations 规范化：丢弃无 ref_id 的项，按 ref_id 去重，最多 MAX_CITATIONS 条 */
  function normalizeCitations(raw, maxN) {
    var out = [];
    if (!isArr(raw)) return out;
    var limit = (typeof maxN === 'number' && maxN > 0) ? maxN : MAX_CITATIONS;
    var seen = {};
    for (var i = 0; i < raw.length; i++) {
      var c = raw[i];
      if (!c || typeof c !== 'object') continue;
      var nc = normalizeCitation(c);
      if (!nc.ref_id || seen[nc.ref_id]) continue;
      seen[nc.ref_id] = true;
      out.push(nc);
      if (out.length >= limit) break;
    }
    return out;
  }

  /* 请求体构造：/autopilot/plan { text, case_id? } */
  function buildPlanPayload(payload) {
    if (typeof payload === 'string') payload = { text: payload };
    payload = payload || {};
    var text = trim(payload.text);
    var cid = trim(payload.case_id != null ? payload.case_id : payload.caseId);
    if (!text) {
      return { error: { code: 'EMPTY_TEXT', message: '请输入一句话指令（例如：帮我做期限督办、重建质检和案件终检）' } };
    }
    var out = { text: text };
    if (cid) out.case_id = cid;
    return { payload: out };
  }

  /* 请求体构造：/autopilot/run { text?, case_id?, steps?（来自 plan）, actor? } */
  function buildRunPayload(payload) {
    payload = payload || {};
    var text = trim(payload.text);
    var cid = trim(payload.case_id != null ? payload.case_id : payload.caseId);
    var actor = trim(payload.actor);
    var out = {};
    if (text) out.text = text;
    if (cid) out.case_id = cid;
    var rawSteps = isArr(payload.steps) ? payload.steps : [];
    var steps = [];
    for (var i = 0; i < rawSteps.length; i++) {
      var s = rawSteps[i];
      if (!s || typeof s !== 'object') continue;
      var args = (s.args && typeof s.args === 'object' && !isArr(s.args)) ? s.args : {};
      var num = (typeof s.step === 'number' && isFinite(s.step) && s.step > 0) ? Math.floor(s.step) : (steps.length + 1);
      steps.push({
        step: num,
        capability: trim(s.capability),
        label: trim(s.label),
        args: args,
        reason: trim(s.reason)
      });
      if (steps.length >= MAX_STEPS) break;
    }
    if (steps.length) out.steps = steps;
    if (actor) out.actor = actor;
    if (!out.text && !out.steps) {
      return { error: { code: 'EMPTY_INPUT', message: '执行需要一句话指令或来自规划的步骤（text / steps 至少一项）' } };
    }
    return { payload: out };
  }

  function normalizePlanSteps(raw) {
    var out = [];
    if (!isArr(raw)) return out;
    for (var i = 0; i < raw.length; i++) {
      var s = raw[i];
      if (!s || typeof s !== 'object') continue;
      var capability = trim(s.capability);
      var label = trim(s.label);
      var reason = trim(s.reason);
      if (!capability && !label && !reason) continue;
      var num = (typeof s.step === 'number' && isFinite(s.step) && s.step > 0) ? Math.floor(s.step) : (out.length + 1);
      out.push({
        step: num,
        capability: capability,
        label: label || capability || ('步骤 ' + num),
        args: (s.args && typeof s.args === 'object' && !isArr(s.args)) ? s.args : {},
        reason: reason
      });
      if (out.length >= MAX_STEPS) break;
    }
    return out;
  }

  function normalizePlan(d) {
    if (!d || typeof d !== 'object') {
      return { ok: false, tool: 'autopilot_plan', code: 'BAD_RESPONSE', message: '后端未返回有效结果。' };
    }
    if (d.ok === false) {
      return {
        ok: false,
        tool: str(d.tool || 'autopilot_plan'),
        code: str(d.code || 'ERROR'),
        message: str(d.message || d.error || 'Autopilot 规划失败')
      };
    }
    return {
      ok: true,
      tool: str(d.tool || 'autopilot_plan'),
      text: str(d.text),
      case_id: str(d.case_id),
      steps: normalizePlanSteps(d.steps),
      summary: str(d.summary),
      warnings: stringArr(d.warnings, MAX_WARNINGS),
      requires_human_review: d.requires_human_review !== false
    };
  }

  function normStepStatus(v) {
    var s = trim(v).toLowerCase();
    if (s === 'ok' || s === 'error') return s;
    if (!s) return 'unknown';
    return s;
  }

  function normalizeRunSteps(raw) {
    var out = [];
    if (!isArr(raw)) return out;
    for (var i = 0; i < raw.length; i++) {
      var s = raw[i];
      if (!s || typeof s !== 'object') continue;
      var num = (typeof s.step === 'number' && isFinite(s.step) && s.step > 0) ? Math.floor(s.step) : (out.length + 1);
      var capability = trim(s.capability);
      var label = trim(s.label);
      var ms = (typeof s.elapsed_ms === 'number' && isFinite(s.elapsed_ms) && s.elapsed_ms >= 0) ? Math.round(s.elapsed_ms) : 0;
      out.push({
        step: num,
        capability: capability,
        label: label || capability || ('步骤 ' + num),
        status: normStepStatus(s.status),
        elapsed_ms: ms,
        result_excerpt: str(s.result_excerpt),
        error_code: str(s.error_code),
        citations: normalizeCitations(s.citations)
      });
      if (out.length >= MAX_STEPS) break;
    }
    return out;
  }

  function normOverall(v, steps) {
    var s = trim(v).toLowerCase();
    if (s === 'ok' || s === 'partial' || s === 'error') return s;
    if (isArr(steps) && steps.length) {
      var okN = 0, errN = 0;
      for (var i = 0; i < steps.length; i++) {
        if (steps[i].status === 'ok') okN++;
        else if (steps[i].status === 'error') errN++;
      }
      if (errN === 0 && okN > 0) return 'ok';
      if (okN > 0 && errN > 0) return 'partial';
      if (errN > 0) return 'error';
    }
    return s || 'unknown';
  }

  function normalizeRun(d) {
    if (!d || typeof d !== 'object') {
      return { ok: false, tool: 'autopilot_run', code: 'BAD_RESPONSE', message: '后端未返回有效结果。' };
    }
    if (d.ok === false) {
      return {
        ok: false,
        tool: str(d.tool || 'autopilot_run'),
        code: str(d.code || 'ERROR'),
        message: str(d.message || d.error || 'Autopilot 执行失败')
      };
    }
    var steps = normalizeRunSteps(d.steps);
    return {
      ok: true,
      tool: str(d.tool || 'autopilot_run'),
      text: str(d.text),
      case_id: str(d.case_id),
      steps: steps,
      overall: normOverall(d.overall, steps),
      report: str(d.report),
      highlights: stringArr(d.highlights, MAX_WARNINGS),
      next_actions: stringArr(d.next_actions, MAX_WARNINGS),
      ai_summary_used: d.ai_summary_used === true,
      audited: d.audited === true,
      warnings: stringArr(d.warnings, MAX_WARNINGS),
      requires_human_review: d.requires_human_review !== false
    };
  }

  function overallLabel(v) {
    var s = trim(v).toLowerCase();
    if (s === 'ok') return '成功';
    if (s === 'partial') return '部分成功';
    if (s === 'error') return '失败';
    if (s === 'unknown' || !s) return '未知';
    return s;
  }
  function overallCls(v) {
    var s = trim(v).toLowerCase();
    if (s === 'ok') return 'ok';
    if (s === 'partial') return 'warn';
    if (s === 'error') return 'err';
    return 'muted';
  }
  function stepStatusLabel(v) {
    var s = trim(v).toLowerCase();
    if (s === 'ok') return '成功';
    if (s === 'error') return '失败';
    if (s === 'unknown' || !s) return '未知';
    return s;
  }
  function stepStatusCls(v) {
    var s = trim(v).toLowerCase();
    if (s === 'ok') return 'ok';
    if (s === 'error') return 'err';
    return 'muted';
  }

  /* 语音播报文本：优先 report，其次顶层 text；去 markdown 装饰；截断到 opts.maxLen（默认 360） */
  function buildSpeakText(result, opts) {
    opts = opts || {};
    var maxLen = (typeof opts.maxLen === 'number' && opts.maxLen > 0) ? Math.floor(opts.maxLen) : MAX_SPEAK_LEN;
    if (!result || typeof result !== 'object') return '';
    var src = trim(result.report);
    if (!src) src = trim(result.text);
    if (!src) return '';
    src = src.replace(/\r\n?/g, '\n');
    src = src.replace(/[*#`>]+/g, '');
    src = src.replace(/^[ \t]*[-•·]\s+/gm, '');
    src = src.replace(/[ \t]+/g, ' ');
    src = src.replace(/\n{2,}/g, '\n');
    src = trim(src);
    if (!src) return '';
    if (src.length > maxLen) return src.slice(0, maxLen) + '……完整内容请查看屏幕。';
    return src;
  }

  /* 生成 Markdown 报告（文字版，预览/导出用） */
  function buildMarkdown(planRes, runRes, meta) {
    meta = meta || {};
    var L = [];
    var i, s, c;
    L.push('# 语音助手 Auto-Pilot 执行报告');
    L.push('');
    L.push('- 案件：' + (trim(meta.caseId || (runRes && runRes.case_id) || (planRes && planRes.case_id)) || '未指定'));
    L.push('- 一句话指令：' + (trim(meta.text) || trim((planRes && planRes.text) || '') || '（无）'));
    L.push('');
    if (planRes && planRes.ok) {
      L.push('## 规划（autopilot_plan）');
      if (trim(planRes.summary)) L.push(trim(planRes.summary));
      var ps = isArr(planRes.steps) ? planRes.steps : [];
      if (!ps.length) L.push('- （无步骤）');
      for (i = 0; i < ps.length; i++) {
        L.push((i + 1) + '. ' + (ps[i].label || ps[i].capability) + (ps[i].capability ? ' [' + ps[i].capability + ']' : '') + (ps[i].reason ? ' — ' + ps[i].reason : ''));
      }
      if (isArr(planRes.warnings) && planRes.warnings.length) {
        L.push('');
        L.push('规划警告：' + planRes.warnings.join('；'));
      }
      L.push('');
    }
    if (runRes && runRes.ok) {
      L.push('## 执行（autopilot_run）');
      L.push('- 总体状态：' + runRes.overall + '（' + overallLabel(runRes.overall) + '）');
      L.push('- AI 总结：' + (runRes.ai_summary_used ? '已使用' : '未使用') + '；审计留痕：' + (runRes.audited ? '是' : '否'));
      if (trim(runRes.text)) L.push('- 返回说明：' + trim(runRes.text));
      L.push('');
      var rs = isArr(runRes.steps) ? runRes.steps : [];
      for (i = 0; i < rs.length; i++) {
        s = rs[i];
        L.push('### 步骤 ' + s.step + '：' + (s.label || s.capability) + (s.capability ? ' [' + s.capability + ']' : ''));
        L.push('- 状态：' + s.status + '（' + stepStatusLabel(s.status) + '）· 耗时 ' + s.elapsed_ms + ' ms');
        if (s.result_excerpt) L.push('- 摘要：' + trim(s.result_excerpt));
        if (s.error_code) L.push('- 错误码：' + s.error_code);
        for (c = 0; c < s.citations.length; c++) {
          L.push('- 引用：[' + s.citations[c].type + '] ' + s.citations[c].title + '（' + s.citations[c].ref_id + '）' + (s.citations[c].snippet ? '：' + s.citations[c].snippet : ''));
        }
        L.push('');
      }
      if (trim(runRes.report)) {
        L.push('## 执行报告');
        L.push(runRes.report);
        L.push('');
      }
      if (runRes.highlights.length) {
        L.push('## 要点');
        for (i = 0; i < runRes.highlights.length; i++) L.push('- ' + runRes.highlights[i]);
        L.push('');
      }
      if (runRes.next_actions.length) {
        L.push('## 下一步建议');
        for (i = 0; i < runRes.next_actions.length; i++) L.push('- ' + runRes.next_actions[i]);
        L.push('');
      }
      if (runRes.warnings.length) {
        L.push('## 警告');
        for (i = 0; i < runRes.warnings.length; i++) L.push('- ' + runRes.warnings[i]);
        L.push('');
      }
    }
    if (!(planRes && planRes.ok) && !(runRes && runRes.ok)) {
      L.push('（尚无规划或执行结果）');
      L.push('');
    }
    L.push('> ' + REVIEW_LINE);
    L.push('');
    return L.join('\n');
  }

  function safeFileName(caseId) {
    var s = String(caseId || 'case').replace(/[\\/:*?"<>|\s]+/g, '_');
    if (!s) s = 'case';
    if (s.length > 40) s = s.slice(0, 40);
    var d = new Date();
    function pad(n) { return n < 10 ? '0' + n : '' + n; }
    return '语音助手AutoPilot_' + s + '_' + d.getFullYear() + pad(d.getMonth() + 1) + pad(d.getDate()) +
      '_' + pad(d.getHours()) + pad(d.getMinutes()) + '.md';
  }

  /* ================================================================== */
  /* HTTP：POST JSON（真实请求，错误如实返回）                              */
  /* ================================================================== */
  function postJson(path, payload, opts) {
    return new Promise(function (resolve) {
      var f = getFetch(opts);
      if (!f) {
        resolve({ ok: false, code: 'NO_FETCH', message: '当前环境不支持网络请求（fetch 不可用）' });
        return;
      }
      var url = String((opts && opts.baseUrl) || apiBase()).replace(/\/+$/, '') + path;
      var body;
      try { body = JSON.stringify(payload); }
      catch (e0) {
        resolve({ ok: false, code: 'BAD_REQUEST', message: '请求序列化失败：' + errMsg(e0) });
        return;
      }
      Promise.resolve().then(function () {
        return f(url, { method: 'POST', headers: { 'Content-Type': 'application/json' }, body: body });
      }).then(function (res) {
        if (!res) throw new Error('无响应');
        return res.text().then(function (txt) { return { res: res, txt: txt }; });
      }).then(function (r) {
        var o = null;
        try { o = r.txt ? JSON.parse(r.txt) : null; } catch (e1) { o = null; }
        if (!r.res.ok) {
          var msg = (o && (o.message || o.error)) ? (o.message || o.error) : clip(r.txt, 200);
          var code = (o && o.code) ? String(o.code) : ('HTTP_' + r.res.status);
          resolve({
            ok: false,
            code: code,
            httpStatus: r.res.status,
            message: 'HTTP ' + r.res.status + '：' + (msg || '请求失败'),
            routeMissing: (r.res.status === 404 || r.res.status === 405)
          });
          return;
        }
        if (!o || typeof o !== 'object') {
          resolve({ ok: false, code: 'BAD_RESPONSE', message: '后端返回不是合法 JSON：' + clip(r.txt, 200) });
          return;
        }
        resolve({ ok: true, httpStatus: r.res.status, data: o });
      }).catch(function (err) {
        resolve({ ok: false, code: 'NETWORK', message: '请求失败：' + errMsg(err) });
      });
    });
  }

  /* POST /autopilot/plan → 规范化结果（绝不静默降级） */
  function plan(payload, opts) {
    opts = opts || {};
    var built = buildPlanPayload(payload);
    if (built.error) {
      return Promise.resolve({ ok: false, tool: 'autopilot_plan', code: built.error.code, message: built.error.message });
    }
    return postJson('/autopilot/plan', built.payload, opts).then(function (r) {
      if (!r.ok) {
        var res = { ok: false, tool: 'autopilot_plan', code: r.code || 'ERROR', message: r.message || 'Autopilot 规划失败' };
        if (r.routeMissing) res.routeMissing = true;
        return res;
      }
      return normalizePlan(r.data);
    });
  }

  /* POST /autopilot/run → 规范化结果 */
  function run(payload, opts) {
    opts = opts || {};
    var built = buildRunPayload(payload);
    if (built.error) {
      return Promise.resolve({ ok: false, tool: 'autopilot_run', code: built.error.code, message: built.error.message });
    }
    return postJson('/autopilot/run', built.payload, opts).then(function (r) {
      if (!r.ok) {
        var res = { ok: false, tool: 'autopilot_run', code: r.code || 'ERROR', message: r.message || 'Autopilot 执行失败' };
        if (r.routeMissing) res.routeMissing = true;
        return res;
      }
      return normalizeRun(r.data);
    });
  }

  /* 全双工实时语音播报（XZDuplexVoice.speak，非 TTS）；不可用时明确报错 */
  function speakText(text, opts) {
    opts = opts || {};
    var clean = trim(text);
    if (!clean) return Promise.resolve({ ok: false, error: '没有可播报的文字' });
    var dv = getVoice(opts);
    if (!voiceAvailable(dv)) {
      return Promise.resolve({ ok: false, error: VOICE_UNAVAILABLE_MSG });
    }
    try {
      return Promise.resolve(dv.speak(clean, opts.speakOpts || {})).then(function (r) {
        if (r && r.ok === false) {
          return { ok: false, error: r.error ? String(r.error) : '全双工实时语音播报失败' };
        }
        return { ok: true, error: '' };
      }, function (e) {
        return { ok: false, error: '全双工实时语音播报失败：' + errMsg(e) };
      });
    } catch (e2) {
      return Promise.resolve({ ok: false, error: '全双工实时语音播报失败：' + errMsg(e2) });
    }
  }

  /* 结束全双工实时会话（若活跃） */
  function stop() {
    var dv = null;
    try { dv = G.XZDuplexVoice || null; } catch (e0) { dv = null; }
    var was = isVoiceActive(dv);
    if (dv && typeof dv.stop === 'function') {
      try { dv.stop(); } catch (e1) {}
    }
    return { ok: true, stopped: was };
  }

  /* ================================================================== */
  /* 样式                                                                 */
  /* ================================================================== */
  function injectStyle() {
    if (injected) return;
    if (typeof document === 'undefined') { injected = true; return; }
    if (document.getElementById(STYLE_ID)) { injected = true; return; }
    var s = document.createElement('style');
    s.id = STYLE_ID;
    s.textContent = [
      '.va-root{margin:6px 0 4px;border:1px solid rgba(245,158,11,.38);border-radius:14px;background:linear-gradient(180deg,rgba(255,255,255,.98),rgba(255,251,245,.97));padding:12px 14px;display:flex;flex-direction:column;gap:9px;color:#1b2436;font-size:12px;line-height:1.55;box-sizing:border-box}',
      '.va-root *{box-sizing:border-box}',
      '.va-head{display:flex;align-items:center;gap:8px;flex-wrap:wrap}',
      '.va-title{font-size:14px;font-weight:700}',
      '.va-sub{font-size:10.5px;color:#7a879f}',
      '.va-chips{display:flex;gap:6px;flex-wrap:wrap}',
      '.va-chip{font-size:10px;font-weight:700;padding:1px 8px;border-radius:7px;border:1px solid rgba(23,38,74,.12);background:rgba(23,38,74,.05);color:#44506a;white-space:nowrap}',
      '.va-chip.ok{background:rgba(74,222,128,.14);border-color:rgba(74,222,128,.4);color:#1e7d4f}',
      '.va-chip.warn{background:rgba(255,196,102,.2);border-color:rgba(255,196,102,.5);color:#8a6415}',
      '.va-chip.err{background:rgba(255,93,162,.14);border-color:rgba(255,93,162,.4);color:#a32857}',
      '.va-chip.info{background:rgba(99,102,241,.12);border-color:rgba(99,102,241,.4);color:#4338ca}',
      '.va-chip.muted{background:rgba(148,163,184,.18);border-color:rgba(148,163,184,.4);color:#4b5563}',
      '.va-row{display:flex;gap:6px;flex-wrap:wrap;align-items:center}',
      '.va-input{flex:1 1 280px;min-width:180px;height:34px;border:1px solid rgba(23,38,74,.16);border-radius:9px;background:#fff;color:#1b2436;font-family:inherit;font-size:12.5px;padding:0 9px;outline:none}',
      '.va-input:focus{border-color:rgba(245,158,11,.75);box-shadow:0 0 0 2px rgba(245,158,11,.14)}',
      '.va-btn{height:30px;font-size:11.5px;padding:0 11px;border-radius:8px;border:1px solid rgba(23,38,74,.12);background:#fff;color:#1b2436;cursor:pointer;font-family:inherit;white-space:nowrap}',
      '.va-btn:hover{border-color:rgba(245,158,11,.65);color:#b45309;background:rgba(245,158,11,.07)}',
      '.va-btn:disabled{opacity:.55;cursor:not-allowed}',
      '.va-btn.primary{background:linear-gradient(120deg,#d97706,#f59e0b);border-color:transparent;color:#fff;font-weight:700}',
      '.va-btn.voice.on{background:linear-gradient(120deg,#b91c1c,#ef4444);border-color:transparent;color:#fff;font-weight:700}',
      '.va-btn.toggle.on{border-color:rgba(20,184,166,.7);color:#0f766e;background:rgba(20,184,166,.12);font-weight:700}',
      '.va-subtitle{border:1px solid rgba(245,158,11,.3);border-radius:11px;background:rgba(245,158,11,.05);padding:7px 10px;display:flex;flex-direction:column;gap:3px}',
      '.va-subline{font-size:11px;color:#4a5670;white-space:pre-wrap;word-break:break-word}',
      '.va-subline.ok{color:#0f766e}',
      '.va-subline.err{color:#a32857}',
      '.va-card{border:1px solid rgba(23,38,74,.1);border-radius:10px;background:#fff;padding:8px 10px;display:flex;flex-direction:column;gap:6px}',
      '.va-card-h{font-size:11.5px;font-weight:700;color:#33405a;display:flex;align-items:center;gap:6px;flex-wrap:wrap}',
      '.va-sec-h{font-size:11px;font-weight:700;color:#44506a;margin-top:2px}',
      '.va-step{border:1px solid rgba(23,38,74,.08);border-left:3px solid #f59e0b;border-radius:8px;background:#fffdf8;padding:6px 8px;display:flex;flex-direction:column;gap:3px}',
      '.va-step.ok{border-left-color:#10b981;background:#f7fefb}',
      '.va-step.err{border-left-color:#ef4444;background:#fffafa}',
      '.va-step-top{display:flex;align-items:center;gap:5px;flex-wrap:wrap}',
      '.va-step-num{font-size:10.5px;font-weight:800;color:#7a879f}',
      '.va-step-label{font-size:12px;font-weight:700;word-break:break-word}',
      '.va-badge{font-size:9.5px;font-weight:700;padding:1px 7px;border-radius:7px;border:1px solid rgba(23,38,74,.12);background:rgba(23,38,74,.05);color:#44506a;white-space:nowrap}',
      '.va-badge.info{background:rgba(99,102,241,.12);border-color:rgba(99,102,241,.4);color:#4338ca}',
      '.va-badge.ok{background:rgba(74,222,128,.14);border-color:rgba(74,222,128,.4);color:#1e7d4f}',
      '.va-badge.warn{background:rgba(255,196,102,.2);border-color:rgba(255,196,102,.5);color:#8a6415}',
      '.va-badge.err{background:rgba(255,93,162,.14);border-color:rgba(255,93,162,.4);color:#a32857}',
      '.va-badge.muted{background:rgba(148,163,184,.18);border-color:rgba(148,163,184,.4);color:#4b5563}',
      '.va-step-cap{font-family:Consolas,Menlo,monospace;font-size:9.5px;padding:1px 5px;border-radius:5px;background:rgba(23,38,74,.05);color:#44506a;word-break:break-all}',
      '.va-step-meta{font-size:10.5px;color:#7a879f}',
      '.va-step-reason{font-size:10.5px;color:#51607a;word-break:break-word}',
      '.va-step-exc{font-size:11.5px;color:#33405a;white-space:pre-wrap;word-break:break-word}',
      '.va-step-err{font-size:10.5px;color:#a32857;word-break:break-word}',
      '.va-cits{display:flex;flex-direction:column;gap:3px}',
      '.va-cit{font-size:10px;color:#51607a;border-left:2px solid rgba(245,158,11,.5);padding:1px 6px;word-break:break-word}',
      '.va-report{border:1px solid rgba(23,38,74,.1);border-radius:9px;background:#fbfcff;padding:8px 10px;display:flex;flex-direction:column;gap:2px;max-height:300px;overflow-y:auto}',
      '.va-rh{font-size:12px;font-weight:800;color:#1b2436;margin-top:4px;white-space:pre-wrap;word-break:break-word}',
      '.va-rp{font-size:11.5px;color:#33405a;white-space:pre-wrap;word-break:break-word}',
      '.va-rli{font-size:11.5px;color:#33405a;white-space:pre-wrap;word-break:break-word;padding-left:4px}',
      '.va-list{margin:0;padding-left:16px;display:flex;flex-direction:column;gap:2px;font-size:11.5px}',
      '.va-list li{word-break:break-word}',
      '.va-empty{font-size:11px;color:#8b96ab;padding:4px 2px}',
      '.va-warn{font-size:11px;font-weight:700;color:#8a6415;background:rgba(255,196,102,.18);border:1px solid rgba(255,196,102,.5);border-radius:8px;padding:4px 8px;word-break:break-word}',
      '.va-err{font-size:11.5px;font-weight:700;color:#a32857;background:rgba(255,93,162,.08);border:1px solid rgba(255,93,162,.35);border-radius:8px;padding:6px 8px;white-space:pre-wrap;word-break:break-word}',
      '.va-status{font-size:10.5px;color:#4a5670;white-space:pre-wrap}',
      '.va-status.ok{color:#1e7d4f}.va-status.err{color:#a32857}.va-status.warn{color:#8a6415}',
      '.va-spoken{font-size:10.5px;color:#0f766e;background:rgba(20,184,166,.07);border:1px solid rgba(20,184,166,.25);border-radius:8px;padding:4px 8px;white-space:pre-wrap;word-break:break-word}',
      '.va-foot{font-size:10px;color:#8a6415;background:rgba(255,196,102,.14);border:1px solid rgba(255,196,102,.4);border-radius:8px;padding:4px 8px}',
      '@media(max-width:760px){.va-root{padding:10px}.va-row .va-btn.primary{flex:1 1 100%}}'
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

  function fallbackCopy(text) {
    try {
      var ta = document.createElement('textarea');
      ta.value = text;
      ta.style.position = 'fixed';
      ta.style.left = '-9999px';
      document.body.appendChild(ta);
      ta.select();
      var ok = false;
      try { ok = document.execCommand('copy'); } catch (e) { ok = false; }
      document.body.removeChild(ta);
      return ok;
    } catch (e2) { return false; }
  }
  function copyText(text, done) {
    if (typeof navigator !== 'undefined' && navigator.clipboard && navigator.clipboard.writeText) {
      navigator.clipboard.writeText(text).then(function () { done(true); }, function () { done(fallbackCopy(text)); });
    } else {
      done(fallbackCopy(text));
    }
  }
  function exportMd(filename, text) {
    try {
      var blob = new Blob([text], { type: 'text/markdown;charset=utf-8' });
      var url = URL.createObjectURL(blob);
      var a = document.createElement('a');
      a.href = url;
      a.download = filename;
      document.body.appendChild(a);
      a.click();
      document.body.removeChild(a);
      setTimeout(function () { try { URL.revokeObjectURL(url); } catch (e) {} }, 1000);
      return true;
    } catch (e2) { return false; }
  }

  /* ================================================================== */
  /* 面板：attachCaseDetail(box, caseId, opts)（幂等）                      */
  /* ================================================================== */
  function attachCaseDetail(box, caseId, opts) {
    if (!box || typeof box.appendChild !== 'function') return null;
    injectStyle();
    var cid = caseId == null ? '' : String(caseId);
    opts = opts || {};

    var existing = (typeof box.querySelector === 'function') ? box.querySelector('.va-root') : null;
    if (existing && existing.__xzVA) {
      var old = existing.__xzVA;
      if (String(old.caseId) !== cid) {
        old.caseId = cid;
        old.planData = null;
        old.runData = null;
        old.speakingLocal = false;
        try { existing.setAttribute('data-case', cid); } catch (e0) {}
        renderEmptyPlan(old);
        renderEmptyRun(old);
        old.els.spoken.textContent = '';
        old.els.spoken.style.display = 'none';
        old.els.input.value = '';
        clearErrors(old);
        clearWarn(old);
        setStatus(old, '已切换到案件 ' + (cid || '（未指定）') + '，请重新输入指令。', '');
      }
      refreshRuntime(old);
      return existing;
    }

    var root = el('div', 'va-root');
    root.setAttribute('data-case', cid);
    var st = {
      caseId: cid, root: root, disposed: false, busy: false,
      duplexLocal: false, autoPlan: false, autoSpeak: true, speakingLocal: false,
      planData: null, runData: null, opts: opts, els: {}, pollTimer: null,
      lastChatUser: '', errLines: []
    };

    /* ---------- 标题 ---------- */
    var head = el('div', 'va-head');
    head.appendChild(el('b', 'va-title', '语音助手 Auto-Pilot（一句话 → 规划 → 多步执行 → 全双工语音播报）'));
    head.appendChild(el('span', 'va-sub', '大模型意图编排后调用犀照真实能力（/autopilot/plan → /autopilot/run）；语音为豆包全双工实时语音（非 TTS）'));
    root.appendChild(head);

    /* ---------- 状态行 ---------- */
    var chips = el('div', 'va-chips');
    var cCase = el('span', 'va-chip info', '案件：' + (cid || '未指定'));
    var cVoice = el('span', 'va-chip info', '全双工语音：检测中…');
    var cDuplex = el('span', 'va-chip muted', '实时语音：检测中…');
    var cPlan = el('span', 'va-chip muted', '规划：未规划');
    var cRun = el('span', 'va-chip muted', '执行：未执行');
    chips.appendChild(cCase);
    chips.appendChild(cVoice);
    chips.appendChild(cDuplex);
    chips.appendChild(cPlan);
    chips.appendChild(cRun);
    root.appendChild(chips);

    /* ---------- 一句话输入 ---------- */
    var inputRow = el('div', 'va-row');
    var input = document.createElement('input');
    input.type = 'text';
    input.className = 'va-input';
    input.placeholder = '输入一句话，例如：帮我做期限督办、重建质检和案件终检';
    input.setAttribute('spellcheck', 'false');
    var btnExample = el('button', 'va-btn', '示例');
    btnExample.type = 'button';
    btnExample.title = '填入示例指令';
    var btnVoice = el('button', 'va-btn voice', '语音提问');
    btnVoice.type = 'button';
    inputRow.appendChild(input);
    inputRow.appendChild(btnExample);
    inputRow.appendChild(btnVoice);
    root.appendChild(inputRow);

    /* ---------- 操作按钮 ---------- */
    var btnRow = el('div', 'va-row');
    var btnPlan = el('button', 'va-btn', '规划');
    btnPlan.type = 'button';
    var btnRun = el('button', 'va-btn primary', '执行');
    btnRun.type = 'button';
    var btnSpeak = el('button', 'va-btn', '语音播报');
    btnSpeak.type = 'button';
    var btnAutoPlan = el('button', 'va-btn toggle', '语音自动规划：关');
    btnAutoPlan.type = 'button';
    btnAutoPlan.setAttribute('aria-pressed', 'false');
    var btnAutoSpeak = el('button', 'va-btn toggle on', '执行后自动播报：开');
    btnAutoSpeak.type = 'button';
    btnAutoSpeak.setAttribute('aria-pressed', 'true');
    btnRow.appendChild(btnPlan);
    btnRow.appendChild(btnRun);
    btnRow.appendChild(btnSpeak);
    btnRow.appendChild(btnAutoPlan);
    btnRow.appendChild(btnAutoSpeak);
    root.appendChild(btnRow);

    /* ---------- 工具按钮 ---------- */
    var toolRow = el('div', 'va-row');
    var btnClear = el('button', 'va-btn', '清空');
    btnClear.type = 'button';
    var btnCopy = el('button', 'va-btn', '复制 JSON');
    btnCopy.type = 'button';
    var btnExport = el('button', 'va-btn', '导出 .md');
    btnExport.type = 'button';
    toolRow.appendChild(btnClear);
    toolRow.appendChild(btnCopy);
    toolRow.appendChild(btnExport);
    root.appendChild(toolRow);

    /* ---------- 实时字幕 ---------- */
    var subtitle = el('div', 'va-subtitle');
    var subLine = el('div', 'va-subline', '实时字幕：未开启语音会话（点击「语音提问」后显示，语音识别到的用户话语会自动填入输入框）。');
    subtitle.appendChild(subLine);
    root.appendChild(subtitle);

    /* ---------- 规划结果 ---------- */
    var planWrap = el('div', 'va-card');
    root.appendChild(planWrap);

    /* ---------- 执行结果 ---------- */
    var runWrap = el('div', 'va-card');
    root.appendChild(runWrap);

    /* ---------- 语音播报文本 / 警告 / 错误 / 状态 ---------- */
    var spokenEl = el('div', 'va-spoken', '');
    spokenEl.style.display = 'none';
    root.appendChild(spokenEl);
    var warnEl = el('div', 'va-warn', '');
    warnEl.style.display = 'none';
    root.appendChild(warnEl);
    var errEl = el('div', 'va-err', '');
    errEl.style.display = 'none';
    root.appendChild(errEl);
    var statusEl = el('div', 'va-status', '');
    root.appendChild(statusEl);

    root.appendChild(el('div', 'va-foot', '固定提示：Auto-Pilot 规划与执行结果由 AI 辅助生成并基于本案真实数据，仅作办案辅助；须办案人员人工复核，不自动作出定性/处罚决定。'));

    st.els = {
      root: root, cCase: cCase, cVoice: cVoice, cDuplex: cDuplex, cPlan: cPlan, cRun: cRun,
      input: input, btnExample: btnExample, btnVoice: btnVoice,
      btnPlan: btnPlan, btnRun: btnRun, btnSpeak: btnSpeak,
      btnAutoPlan: btnAutoPlan, btnAutoSpeak: btnAutoSpeak,
      btnClear: btnClear, btnCopy: btnCopy, btnExport: btnExport,
      sub: subLine, planWrap: planWrap, runWrap: runWrap,
      spoken: spokenEl, warn: warnEl, err: errEl, status: statusEl
    };
    var els = st.els;

    /* ---------- 面板内部辅助 ---------- */
    function setChip(node, text, cls) {
      node.textContent = text;
      node.className = 'va-chip ' + (cls || 'muted');
    }
    function setStatus(text, cls) {
      els.status.textContent = text;
      els.status.className = 'va-status' + (cls ? ' ' + cls : '');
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
    st.clearErrors = clearErrors;
    function showWarn(msg) {
      els.warn.textContent = msg;
      els.warn.style.display = '';
    }
    function clearWarn() {
      els.warn.textContent = '';
      els.warn.style.display = 'none';
    }
    st.clearWarn = clearWarn;

    function syncButtons() {
      var busy = !!st.busy;
      els.btnPlan.disabled = busy;
      els.btnRun.disabled = busy;
      els.btnSpeak.disabled = busy || !st.runData;
      els.btnExample.disabled = busy;
      els.btnAutoPlan.disabled = busy;
      els.btnAutoSpeak.disabled = busy;
      els.btnCopy.disabled = busy;
      els.btnExport.disabled = busy;
      els.btnClear.disabled = busy;
    }
    st.syncButtons = syncButtons;

    function refreshRuntime() {
      if (st.disposed) return;
      var dv = getVoice(st.opts);
      var avail = voiceAvailable(dv);
      var active = isVoiceActive(dv);
      if (!avail) setChip(els.cVoice, '全双工语音：未加载（XZDuplexVoice）', 'err');
      else if (active) setChip(els.cVoice, '全双工语音：会话中', 'ok');
      else setChip(els.cVoice, '全双工语音：就绪（未开启）', 'info');

      if (st.duplexLocal && active) {
        var buf = readVoiceBufs();
        var tail = '';
        if (st.caseId) tail += '案件 ' + st.caseId + ' · ';
        if (buf.ok) {
          subLine.textContent = '实时字幕 ｜ 你说：' + (buf.user || '…') + ' ｜ 助手：' + (buf.asst || '…');
          subLine.className = 'va-subline ok';
        } else {
          subLine.textContent = '实时字幕不可用：无法读取 voice.js 的实时文本缓冲（未修改 voice.js）；语音最终转写仍会从对话区读取。';
          subLine.className = 'va-subline err';
        }
        setChip(els.cDuplex, '实时语音：会话中' + (tail ? ' · ' + tail : ''), 'ok');
        els.btnVoice.textContent = '停止语音';
        els.btnVoice.className = 'va-btn voice on';
      } else {
        subLine.textContent = active && !st.duplexLocal
          ? '实时字幕：当前有其他全双工语音会话在进行（非本面板开启）。'
          : '实时字幕：未开启语音会话（点击「语音提问」后显示，语音识别到的用户话语会自动填入输入框）。';
        subLine.className = 'va-subline';
        setChip(els.cDuplex, active ? '实时语音：其他会话进行中' : '实时语音：未开启', active ? 'warn' : 'muted');
        els.btnVoice.textContent = '语音提问';
        els.btnVoice.className = 'va-btn voice';
        if (st.duplexLocal && !active) {
          st.duplexLocal = false;
          setStatus('全双工实时语音会话已结束。', 'warn');
        }
      }
      if (st.planData && st.planData.ok) setChip(els.cPlan, '规划：' + st.planData.steps.length + ' 步', 'ok');
      else if (!st.busy && !st.planData) setChip(els.cPlan, '规划：未规划', 'muted');
      if (st.runData && st.runData.ok) setChip(els.cRun, '执行：' + overallLabel(st.runData.overall), overallCls(st.runData.overall));
      else if (!st.busy && !st.runData) setChip(els.cRun, '执行：未执行', 'muted');

      /* 语音最终转写捕获：voice.js 在用户语音 final 时向 #chatScroll 追加 .msg.user */
      if (st.duplexLocal && active) {
        var last = readLastUserChat();
        if (last && last !== st.lastChatUser) {
          st.lastChatUser = last;
          els.input.value = last;
          if (st.autoPlan && !st.busy) {
            setStatus('已捕获语音指令，自动送入规划：' + clip(last, 60), '');
            doPlan();
          }
        }
      }
    }
    st.refreshRuntime = refreshRuntime;

    function renderEmptyPlan(target) {
      clear(target);
      target.appendChild(el('div', 'va-card-h', '规划结果'));
      target.appendChild(el('div', 'va-empty', '尚无规划结果：输入一句话后点击「规划」；也可直接点击「执行」由后端自行规划（/autopilot/run 不带 steps）。'));
    }
    function renderEmptyRun(target) {
      clear(target);
      target.appendChild(el('div', 'va-card-h', '执行结果'));
      target.appendChild(el('div', 'va-empty', '尚无执行结果：规划后点击「执行」运行多步编排并汇总报告；执行完成后可用全双工语音播报。'));
    }
    st.renderEmptyPlan = function () { renderEmptyPlan(els.planWrap); };
    st.renderEmptyRun = function () { renderEmptyRun(els.runWrap); };

    function appendWarnings(target, warnings, title) {
      if (!isArr(warnings) || !warnings.length) return;
      var w = el('div', 'va-warn', title + '：' + warnings.join('；'));
      target.appendChild(w);
    }

    function renderPlan(res) {
      clear(els.planWrap);
      els.planWrap.appendChild(el('div', 'va-card-h', '规划结果（' + res.tool + ' · ' + res.steps.length + ' 步）'));
      if (trim(res.text)) els.planWrap.appendChild(el('div', 'va-rp', res.text));
      if (trim(res.summary)) els.planWrap.appendChild(el('div', 'va-rp', '摘要：' + res.summary));
      if (res.case_id) els.planWrap.appendChild(el('div', 'va-step-meta', '案件：' + res.case_id));
      if (!res.steps.length) {
        els.planWrap.appendChild(el('div', 'va-empty', '规划未返回步骤：可直接点击「执行」由后端自行规划。'));
      } else {
        els.planWrap.appendChild(el('div', 'va-sec-h', '步骤列表（来自 /autopilot/plan）'));
        for (var i = 0; i < res.steps.length; i++) {
          var s = res.steps[i];
          var row = el('div', 'va-step');
          var top = el('div', 'va-step-top');
          top.appendChild(el('span', 'va-step-num', '#' + s.step));
          top.appendChild(el('span', 'va-step-label', s.label));
          if (s.capability) top.appendChild(el('span', 'va-step-cap', s.capability));
          row.appendChild(top);
          if (s.reason) row.appendChild(el('div', 'va-step-reason', '理由：' + s.reason));
          els.planWrap.appendChild(row);
        }
      }
      appendWarnings(els.planWrap, res.warnings, '规划警告');
      if (res.requires_human_review) els.planWrap.appendChild(el('div', 'va-warn', '规划结果须办案人员人工复核后再执行。'));
    }

    function renderPlanError(res) {
      clear(els.planWrap);
      els.planWrap.appendChild(el('div', 'va-card-h', '规划结果'));
      var msg = (res.message || 'Autopilot 规划失败') + (res.code ? '（' + res.code + '）' : '');
      if (res.routeMissing) {
        msg += '\n规划接口不可用（HTTP 404/405）：后端可能尚未集成 /autopilot/plan；可直接点击「执行」由 /autopilot/run 自行规划（不带 steps）。';
      }
      els.planWrap.appendChild(el('div', 'va-err', msg));
    }

    function renderRun(res) {
      clear(els.runWrap);
      var h = el('div', 'va-card-h');
      h.appendChild(el('span', '', '执行结果'));
      h.appendChild(el('span', 'va-badge ' + overallCls(res.overall), '总体：' + res.overall + '（' + overallLabel(res.overall) + '）'));
      h.appendChild(el('span', 'va-badge ' + (res.ai_summary_used ? 'ok' : 'muted'), 'AI 总结：' + (res.ai_summary_used ? '已使用' : '未使用')));
      h.appendChild(el('span', 'va-badge ' + (res.audited ? 'ok' : 'muted'), '审计留痕：' + (res.audited ? '是' : '否')));
      els.runWrap.appendChild(h);
      if (trim(res.text)) els.runWrap.appendChild(el('div', 'va-rp', res.text));
      if (res.case_id) els.runWrap.appendChild(el('div', 'va-step-meta', '案件：' + res.case_id));

      els.runWrap.appendChild(el('div', 'va-sec-h', '步骤执行情况（' + res.steps.length + ' 步）'));
      if (!res.steps.length) {
        els.runWrap.appendChild(el('div', 'va-empty', '后端未返回步骤明细。'));
      }
      for (var i = 0; i < res.steps.length; i++) {
        var s = res.steps[i];
        var row = el('div', 'va-step ' + (s.status === 'ok' ? 'ok' : (s.status === 'error' ? 'err' : '')));
        var top = el('div', 'va-step-top');
        top.appendChild(el('span', 'va-badge ' + stepStatusCls(s.status), s.status + ' · ' + stepStatusLabel(s.status)));
        top.appendChild(el('span', 'va-step-num', '#' + s.step));
        top.appendChild(el('span', 'va-step-label', s.label));
        if (s.capability) top.appendChild(el('span', 'va-step-cap', s.capability));
        top.appendChild(el('span', 'va-step-meta', '耗时 ' + s.elapsed_ms + ' ms'));
        row.appendChild(top);
        if (trim(s.result_excerpt)) row.appendChild(el('div', 'va-step-exc', s.result_excerpt));
        if (s.error_code) row.appendChild(el('div', 'va-step-err', '错误码：' + s.error_code));
        if (s.citations && s.citations.length) {
          var cw = el('div', 'va-cits');
          for (var c = 0; c < s.citations.length; c++) {
            var ct = s.citations[c];
            cw.appendChild(el('div', 'va-cit', '[' + typeLabel(ct.type) + '] ' + ct.title + '（' + ct.ref_id + '）' + (ct.snippet ? '：' + clip(ct.snippet, 120) : '')));
          }
          row.appendChild(cw);
        }
        els.runWrap.appendChild(row);
      }

      if (trim(res.report)) {
        els.runWrap.appendChild(el('div', 'va-sec-h', '执行报告'));
        var rep = el('div', 'va-report');
        var lines = res.report.replace(/\r\n?/g, '\n').split('\n');
        for (var li = 0; li < lines.length; li++) {
          var raw = lines[li];
          var t = trim(raw);
          if (!t) continue;
          if (/^#{1,6}\s+/.test(t)) {
            rep.appendChild(el('div', 'va-rh', t.replace(/^#{1,6}\s+/, '')));
          } else if (/^[-*•]\s+/.test(t)) {
            rep.appendChild(el('div', 'va-rli', '• ' + t.replace(/^[-*•]\s+/, '')));
          } else {
            rep.appendChild(el('div', 'va-rp', t));
          }
        }
        els.runWrap.appendChild(rep);
      }
      if (res.highlights.length) {
        els.runWrap.appendChild(el('div', 'va-sec-h', '要点（highlights）'));
        var hl = document.createElement('ul');
        hl.className = 'va-list';
        for (var hi = 0; hi < res.highlights.length; hi++) hl.appendChild(el('li', '', res.highlights[hi]));
        els.runWrap.appendChild(hl);
      }
      if (res.next_actions.length) {
        els.runWrap.appendChild(el('div', 'va-sec-h', '下一步建议（next_actions）'));
        var na = document.createElement('ul');
        na.className = 'va-list';
        for (var ni = 0; ni < res.next_actions.length; ni++) na.appendChild(el('li', '', res.next_actions[ni]));
        els.runWrap.appendChild(na);
      }
      appendWarnings(els.runWrap, res.warnings, '执行警告');
      if (res.requires_human_review) els.runWrap.appendChild(el('div', 'va-warn', '执行结果须办案人员人工复核，不构成定性/处罚决定。'));
    }

    function renderRunError(res) {
      clear(els.runWrap);
      els.runWrap.appendChild(el('div', 'va-card-h', '执行结果'));
      var msg = (res.message || 'Autopilot 执行失败') + (res.code ? '（' + res.code + '）' : '');
      if (res.routeMissing) msg += '\n执行接口不可用（HTTP 404/405）：后端可能尚未集成 /autopilot/run。';
      els.runWrap.appendChild(el('div', 'va-err', msg));
    }

    /* ---------- 语音提问：全双工实时语音 start/stop ---------- */
    function doVoiceToggle() {
      if (st.disposed) return;
      var dv = getVoice(st.opts);
      if (!voiceCanStart(dv)) {
        clearErrors();
        showError(voiceAvailable(dv)
          ? '全双工语音模块不支持启动实时会话（XZDuplexVoice.start 缺失），无法语音提问'
          : '全双工语音模块（XZDuplexVoice）未加载，无法启动语音提问');
        setStatus('语音提问不可用：全双工语音模块未加载或缺少 start 接口。', 'err');
        return;
      }
      if (isVoiceActive(dv) && st.duplexLocal) {
        try { dv.stop(); } catch (e0) {}
        st.duplexLocal = false;
        setStatus('已结束全双工实时语音会话。', 'warn');
        refreshRuntime();
        return;
      }
      clearErrors();
      setStatus('正在启动全双工实时语音会话（请允许麦克风）…', '');
      st.lastChatUser = readLastUserChat();
      try {
        Promise.resolve(dv.start()).then(function (r) {
          if (st.disposed) return;
          if (r && r.ok === false) {
            st.duplexLocal = false;
            showError('语音提问启动失败：' + (r.error ? String(r.error) : '未知错误'));
            setStatus('语音提问启动失败（已显示真实原因）。', 'err');
            refreshRuntime();
            return;
          }
          st.duplexLocal = true;
          st.lastChatUser = readLastUserChat();
          setStatus('全双工实时语音会话已开启：直接说话即可，识别到的用户话语会自动填入输入框。', 'ok');
          refreshRuntime();
        }, function (e1) {
          if (st.disposed) return;
          st.duplexLocal = false;
          showError('语音提问启动失败：' + errMsg(e1));
          setStatus('语音提问启动失败（已显示真实原因）。', 'err');
          refreshRuntime();
        });
      } catch (e2) {
        st.duplexLocal = false;
        showError('语音提问启动失败：' + errMsg(e2));
        setStatus('语音提问启动失败（已显示真实原因）。', 'err');
        refreshRuntime();
      }
    }

    /* ---------- 规划 /autopilot/plan ---------- */
    function doPlan() {
      if (st.busy || st.disposed) return;
      var text = trim(els.input.value);
      if (!text) {
        clearErrors();
        showError('请输入一句话指令（例如：' + EXAMPLE_TEXT + '）');
        setStatus('指令为空，无法规划。', 'err');
        return;
      }
      st.busy = true;
      syncButtons();
      clearErrors();
      clearWarn();
      setStatus('正在调用 /autopilot/plan 规划（大模型意图编排）…', '');
      setChip(els.cPlan, '规划：规划中…', 'info');
      clear(els.planWrap);
      els.planWrap.appendChild(el('div', 'va-card-h', '规划结果'));
      els.planWrap.appendChild(el('div', 'va-empty', '正在调用 /autopilot/plan…'));
      plan({ text: text, case_id: st.caseId }, st.opts).then(function (res) {
        if (st.disposed) return;
        st.busy = false;
        syncButtons();
        if (res && res.ok) {
          st.planData = res;
          renderPlan(res);
          setStatus('规划完成：' + res.steps.length + ' 步' + (res.summary ? ' · ' + clip(res.summary, 80) : '') + '；可点击「执行」。', 'ok');
        } else {
          st.planData = null;
          renderPlanError(res || { code: 'ERROR', message: 'Autopilot 规划失败' });
          var m = (res && res.message) ? res.message : 'Autopilot 规划失败';
          showError('规划失败：' + m + (res && res.code ? '（' + res.code + '）' : ''));
          setStatus('规划失败：' + m + (res && res.routeMissing ? '（可直接点击「执行」由后端自行规划）' : ''), 'err');
        }
        refreshRuntime();
      });
    }

    /* ---------- 执行 /autopilot/run ---------- */
    function doRun() {
      if (st.busy || st.disposed) return;
      var text = trim(els.input.value);
      var steps = (st.planData && st.planData.ok && isArr(st.planData.steps) && st.planData.steps.length) ? st.planData.steps : null;
      if (!steps && !text) {
        clearErrors();
        showError('请先输入一句话指令，或先点击「规划」生成步骤。');
        setStatus('没有可执行的内容（指令与步骤均为空）。', 'err');
        return;
      }
      var payload = { case_id: st.caseId };
      if (text) payload.text = text;
      if (steps) payload.steps = steps;
      st.busy = true;
      syncButtons();
      clearErrors();
      clearWarn();
      els.spoken.textContent = '';
      els.spoken.style.display = 'none';
      setStatus('正在调用 /autopilot/run 执行' + (steps ? '（' + steps.length + ' 步）' : '（后端自行规划，不带 steps）') + '…', '');
      setChip(els.cRun, '执行：执行中…', 'info');
      clear(els.runWrap);
      els.runWrap.appendChild(el('div', 'va-card-h', '执行结果'));
      els.runWrap.appendChild(el('div', 'va-empty', '正在调用 /autopilot/run…'));
      run(payload, st.opts).then(function (res) {
        if (st.disposed) return;
        st.busy = false;
        syncButtons();
        if (res && res.ok) {
          st.runData = res;
          syncButtons();
          if (res.case_id) {
            try { els.cCase.textContent = '案件：' + res.case_id; } catch (e0) {}
          }
          renderRun(res);
          setStatus('执行完成：总体 ' + res.overall + '（' + overallLabel(res.overall) + '）· ' + res.steps.length + ' 步' +
            (res.audited ? ' · 已审计留痕' : '') + (res.ai_summary_used ? ' · 已用 AI 总结' : ''), res.overall === 'ok' ? 'ok' : (res.overall === 'partial' ? 'warn' : 'err'));
          if (st.autoSpeak) doSpeak(true);
        } else {
          st.runData = null;
          renderRunError(res || { code: 'ERROR', message: 'Autopilot 执行失败' });
          var m = (res && res.message) ? res.message : 'Autopilot 执行失败';
          showError('执行失败：' + m + (res && res.code ? '（' + res.code + '）' : ''));
          setStatus('执行失败：' + m, 'err');
        }
        refreshRuntime();
      });
    }

    /* ---------- 全双工语音播报（XZDuplexVoice.speak，非 TTS） ---------- */
    function doSpeak(auto) {
      if (st.disposed) return;
      var txt = buildSpeakText(st.runData);
      if (!txt) {
        if (!auto) {
          clearErrors();
          showError('尚无执行结果可播报：请先点击「执行」。');
          setStatus('没有可播报的执行报告。', 'err');
        }
        return;
      }
      var dv = getVoice(st.opts);
      if (!voiceAvailable(dv)) {
        showError(VOICE_UNAVAILABLE_MSG);
        setStatus(VOICE_UNAVAILABLE_MSG + (auto ? '（已跳过自动播报，结果已完整显示在屏幕）' : ''), 'err');
        return;
      }
      els.spoken.style.display = '';
      els.spoken.textContent = '语音播报文本（全双工实时语音 · 非 TTS）：' + txt;
      setStatus('正在交由豆包全双工实时语音播报执行报告…', '');
      speakText(txt, { voice: dv }).then(function (r) {
        if (st.disposed) return;
        if (r && r.ok) {
          setStatus('已交由全双工实时语音播报（非 TTS）。', 'ok');
        } else {
          var em = (r && r.error) ? r.error : '全双工实时语音播报失败';
          showError('语音播报失败：' + em);
          setStatus('语音播报失败：' + em, 'err');
        }
      });
    }

    /* ---------- 清空 / 复制 / 导出 ---------- */
    function doClear() {
      if (st.busy) return;
      st.planData = null;
      st.runData = null;
      els.input.value = '';
      renderEmptyPlan(els.planWrap);
      renderEmptyRun(els.runWrap);
      els.spoken.textContent = '';
      els.spoken.style.display = 'none';
      clearErrors();
      clearWarn();
      setStatus('已清空。', '');
      refreshRuntime();
      syncButtons();
    }
    function doCopyJson() {
      var data = { case_id: st.caseId, text: trim(els.input.value), plan: st.planData, run: st.runData };
      var txt;
      try { txt = JSON.stringify(data, null, 2); } catch (e0) { txt = ''; }
      if (!txt) { showError('JSON 序列化失败，无法复制。'); return; }
      copyText(txt, function (ok) {
        if (st.disposed) return;
        setStatus(ok ? '已复制规划+执行 JSON 到剪贴板。' : '复制失败：剪贴板不可用，请改用「导出 .md」。', ok ? 'ok' : 'err');
      });
    }
    function doExportMd() {
      var md = buildMarkdown(st.planData, st.runData, { caseId: st.caseId, text: trim(els.input.value) });
      var ok = exportMd(safeFileName(st.caseId), md);
      setStatus(ok ? '已导出 Markdown 报告（' + safeFileName(st.caseId) + '）。' : '导出失败：浏览器不支持文件下载。', ok ? 'ok' : 'err');
    }

    /* ---------- 绑定 ---------- */
    btnExample.onclick = function () {
      if (st.busy) return;
      els.input.value = EXAMPLE_TEXT;
      setStatus('已填入示例指令，可点击「规划」或「执行」。', '');
    };
    btnVoice.onclick = doVoiceToggle;
    btnPlan.onclick = doPlan;
    btnRun.onclick = doRun;
    btnSpeak.onclick = function () { doSpeak(false); };
    btnAutoPlan.onclick = function () {
      st.autoPlan = !st.autoPlan;
      els.btnAutoPlan.textContent = '语音自动规划：' + (st.autoPlan ? '开' : '关');
      els.btnAutoPlan.className = 'va-btn toggle' + (st.autoPlan ? ' on' : '');
      els.btnAutoPlan.setAttribute('aria-pressed', st.autoPlan ? 'true' : 'false');
    };
    btnAutoSpeak.onclick = function () {
      st.autoSpeak = !st.autoSpeak;
      els.btnAutoSpeak.textContent = '执行后自动播报：' + (st.autoSpeak ? '开' : '关');
      els.btnAutoSpeak.className = 'va-btn toggle' + (st.autoSpeak ? ' on' : '');
      els.btnAutoSpeak.setAttribute('aria-pressed', st.autoSpeak ? 'true' : 'false');
    };
    btnClear.onclick = doClear;
    btnCopy.onclick = doCopyJson;
    btnExport.onclick = doExportMd;
    input.onkeydown = function (ev) {
      ev = ev || (typeof event !== 'undefined' ? event : null);
      if (ev && (ev.key === 'Enter' || ev.keyCode === 13)) {
        if (ev.preventDefault) ev.preventDefault();
        doPlan();
      }
    };

    root.__xzVA = st;
    box.appendChild(root);

    renderEmptyPlan(els.planWrap);
    renderEmptyRun(els.runWrap);
    refreshRuntime();
    syncButtons();

    if (typeof setInterval === 'function') {
      st.pollTimer = setInterval(function () {
        if (st.disposed) return;
        refreshRuntime();
      }, 500);
      if (st.pollTimer && typeof st.pollTimer.unref === 'function') st.pollTimer.unref();
    }

    var cleanupFn = null;
    try {
      if (typeof xregisterDetailCleanup === 'function') cleanupFn = xregisterDetailCleanup;
      else if (G && typeof G.xregisterDetailCleanup === 'function') cleanupFn = G.xregisterDetailCleanup;
    } catch (eC) { cleanupFn = null; }
    if (typeof cleanupFn === 'function') {
      cleanupFn(function () {
        st.disposed = true;
        try { if (st.pollTimer) clearInterval(st.pollTimer); } catch (e1) {}
        st.pollTimer = null;
        if (st.duplexLocal) {
          try { var dv = getVoice(st.opts); if (dv && typeof dv.stop === 'function' && isVoiceActive(dv)) dv.stop(); } catch (e2) {}
          st.duplexLocal = false;
        }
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
    plan: plan,
    run: run,
    speakText: speakText,
    stop: stop,
    state: function () {
      var dv = null;
      try { dv = G.XZDuplexVoice || null; } catch (e0) { dv = null; }
      return { stylesInjected: injected, duplexAvailable: voiceAvailable(dv), duplexActive: isVoiceActive(dv) };
    },
    _core: {
      buildPlanPayload: buildPlanPayload,
      buildRunPayload: buildRunPayload,
      normalizePlan: normalizePlan,
      normalizeRun: normalizeRun,
      normalizePlanSteps: normalizePlanSteps,
      normalizeRunSteps: normalizeRunSteps,
      normalizeCitations: normalizeCitations,
      normalizeCitation: normalizeCitation,
      normOverall: normOverall,
      overallLabel: overallLabel,
      overallCls: overallCls,
      stepStatusLabel: stepStatusLabel,
      stepStatusCls: stepStatusCls,
      buildSpeakText: buildSpeakText,
      buildMarkdown: buildMarkdown,
      safeFileName: safeFileName,
      stringArr: stringArr,
      typeLabel: typeLabel,
      voiceAvailable: voiceAvailable,
      EXAMPLE_TEXT: EXAMPLE_TEXT,
      MAX_SPEAK_LEN: MAX_SPEAK_LEN,
      REVIEW_LINE: REVIEW_LINE,
      VOICE_UNAVAILABLE_MSG: VOICE_UNAVAILABLE_MSG
    }
  };
  G.XZVoiceAuto = api;
  if (typeof module !== 'undefined' && module.exports) module.exports = api;
})();
