/* 犀照 · 统一语义指令总线（XZCmd）、交互权限注册表（XZPerm）与命令面板
 * 设计目标：
 *   1) 目录化注册 + 单一执行入口 route()/exec()，语音 / 文字 / 手势 / 命令面板共用；
 *   2) 纯函数核心（归一化、同义词、打分、AI 问题排除、权限存储）可在 Node 下离线测试；
 *   3) 所有 run 均调用既有真实函数/真实 DOM 入口，不伪造业务数据。
 */
(function (root, factory) {
  'use strict';
  var api = factory(root);
  if (typeof module === 'object' && module.exports) module.exports = api;
}(typeof window !== 'undefined' ? window : (typeof globalThis !== 'undefined' ? globalThis : this), function (root) {
  'use strict';

  var IS_BROWSER = (typeof window !== 'undefined' && typeof document !== 'undefined' && root === window);
  var VERSION = '1.1.0';

  /* ---------------- 基础存储 ---------------- */
  function memoryStorage() {
    var data = {};
    return {
      getItem: function (k) { return Object.prototype.hasOwnProperty.call(data, k) ? data[k] : null; },
      setItem: function (k, v) { data[k] = String(v); },
      removeItem: function (k) { delete data[k]; }
    };
  }
  function pickStorage(preferred) {
    try {
      if (preferred && typeof preferred.getItem === 'function' && typeof preferred.setItem === 'function') {
        var probe = '__xz_probe_' + Math.random().toString(36).slice(2);
        preferred.setItem(probe, '1');
        preferred.removeItem(probe);
        return preferred;
      }
    } catch (e) {}
    return memoryStorage();
  }
  var fallbackStore = memoryStorage();

  /* ---------------- 文本归一化 / 同义词 ---------------- */
  /* 顺序敏感：先长后短，先词组后动词；命令候选与用户输入执行同一套 canon，保证一致 */
  var SYN_RULES = [
    ['现场模拟', '现场3d'], ['三维现场', '现场3d'], ['3d现场', '现场3d'], ['现场三维', '现场3d'],
    ['看三维', '看现场3d'], ['看现场', '看现场3d'],
    ['配置', '设置'], ['偏好', '设置'], ['设定', '设置'],
    ['切换到', '开'], ['切到', '开'], ['打开', '开'], ['开启', '开'], ['启用', '开'],
    ['启动', '开'], ['进入', '开'], ['跳到', '开'], ['前往', '开'], ['回到', '开'],
    ['退出', '关闭'], ['关掉', '关闭'], ['停用', '关闭'], ['禁用', '关闭'], ['停止', '关闭'], ['合上', '关闭'],
    ['一个', ''], ['一下', '']
  ];

  function normText(s) {
    var t = String(s == null ? '' : s).toLowerCase();
    t = t.replace(/[！-～]/g, function (ch) { return String.fromCharCode(ch.charCodeAt(0) - 0xfee0); });
    t = t.replace(/[\s　]+/g, '');
    t = t.replace(/[，。、！？；：""''「」『』（）()\[\]【】《》<>·…—\-_,.!?;:'"~`@#$%^&*+=|\\/{}]/g, '');
    return t;
  }
  function canonText(s) {
    var t = normText(s);
    for (var i = 0; i < SYN_RULES.length; i++) {
      var src = SYN_RULES[i][0], dst = SYN_RULES[i][1];
      if (src && t.indexOf(src) >= 0) t = t.split(src).join(dst);
    }
    return t;
  }
  function stripPolite(raw) {
    var t = normText(raw);
    t = t.replace(/^(请帮我|麻烦帮我|帮我|请帮|帮忙|麻烦你|麻烦|请给我|给我|请你|请|你)/, '');
    t = t.replace(/(谢谢|吧|好吗|可以吗|行吗)$/, '');
    return t;
  }
  function canonQuery(raw) { return canonText(stripPolite(raw)); }

  /* ---------------- AI 问题排除（避免误拦交给大模型的自然语言请求） ---------------- */
  var AI_QUERY_RE = /分析|研判|总结|概要|摘要|概括|梳理|归纳|提炼|建议|意见|如何|怎么|怎样|为什么|为何|什么|哪些|哪个|多少|是否|有没有|介绍一下|解释|评估|预测|推理|告诉我|怎么回事|什么意思|这是什么|案件进展|情况如何|超期期限|帮我查|查一下|查查|查询|看看|看一下|讲讲|说说|汇报|运行.{0,10}agent/;
  function isAIQuery(raw) {
    var s = String(raw == null ? '' : raw);
    var compact = s.replace(/\s+/g, '');
    if (!compact) return false;
    if (/[?？]\s*$/.test(s) || /[吗呢][?？。.!！\s]*$/.test(s)) return true;
    var t = normText(s);
    if (AI_QUERY_RE.test(t)) return true;
    if (/^查(?!看)/.test(t)) return true; // “查……”通常是查询请求；查看由短语黑名单兜底
    return false;
  }

  /* ---------------- 打分：精确 > 前缀 > 子串 > 词序列 > 模糊 ---------------- */
  function tokensOf(s) {
    var out = [], re = /[a-z0-9]+|[一-鿿]/g, m;
    while ((m = re.exec(s))) out.push(m[0]);
    return out;
  }
  function bigramsOf(tokens) {
    var out = [];
    if (!tokens.length) return out;
    if (tokens.length === 1) { out.push(tokens[0]); return out; }
    for (var i = 0; i < tokens.length - 1; i++) out.push(tokens[i] + '' + tokens[i + 1]);
    return out;
  }
  function wordSeqScore(q, c) {
    var qb = bigramsOf(tokensOf(q)), cb = bigramsOf(tokensOf(c));
    if (!qb.length || !cb.length) return 0;
    var pos = 0, matched = 0;
    for (var a = 0; a < qb.length; a++) {
      for (var b = pos; b < cb.length; b++) {
        if (cb[b] === qb[a]) { matched++; pos = b + 1; break; }
      }
    }
    var ratio = matched / qb.length;
    return ratio >= 0.5 ? 55 * ratio : 0;
  }
  function fuzzyScore(q, c) {
    var n = q.length, m = c.length;
    if (!n || !m || n > 64 || m > 64) return 0;
    var dp = new Array(m + 1);
    for (var j = 0; j <= m; j++) dp[j] = 0;
    for (var i = 1; i <= n; i++) {
      var prev = 0;
      for (var j2 = 1; j2 <= m; j2++) {
        var tmp = dp[j2];
        if (q.charAt(i - 1) === c.charAt(j2 - 1)) dp[j2] = prev + 1;
        else dp[j2] = Math.max(dp[j2], dp[j2 - 1]);
        prev = tmp;
      }
    }
    var lcs = dp[m];
    if (lcs < 2 && n >= 2) return 0;
    var ratio = lcs / Math.max(n, m);
    var cov = lcs / n;
    return 50 * (0.55 * ratio + 0.45 * cov);
  }
  function scorePair(q, c) {
    if (!q || !c) return 0;
    if (q === c) return 100;
    if (q.length >= 2 && c.indexOf(q) === 0) return 85;
    if (c.length >= 3 && q.indexOf(c) === 0 && q.length - c.length <= 4) return 82;
    if (q.length >= 2 && c.indexOf(q) >= 0) return 70 + 5 * (q.length / c.length);
    if (c.length >= 3 && q.indexOf(c) >= 0 && q.length - c.length <= 6) return 65 + 5 * (c.length / q.length);
    var seq = wordSeqScore(q, c);
    var fz = fuzzyScore(q, c);
    return Math.max(seq, fz);
  }

  /* ---------------- 权限注册表 XZPerm ---------------- */
  var SCOPES = ['navigate', 'settings', 'operate'];
  var SOURCE_LABELS = { voice: '语音', text: '文字', gesture: '手势' };
  var SCOPE_LABELS = { navigate: '打开/导航功能', settings: '修改设置', operate: '执行案件/导出操作' };
  var DEFAULT_PERMS = {
    voice: { navigate: true, settings: true, operate: true },
    text: { navigate: true, settings: true, operate: true },
    gesture: { navigate: true, settings: false, operate: true }
  };
  var PERM_KEY = 'xz_perm_v1';

  function clonePerms(src) {
    var out = {};
    Object.keys(DEFAULT_PERMS).forEach(function (s) {
      out[s] = {};
      SCOPES.forEach(function (sc) { out[s][sc] = !!(src && src[s] && src[s][sc]); });
    });
    return out;
  }
  function createPerm(opts) {
    opts = opts || {};
    var storage = pickStorage(opts.storage);
    var key = opts.key || PERM_KEY;
    var data = load();
    function load() {
      var d = clonePerms(DEFAULT_PERMS);
      try {
        var raw = storage.getItem(key);
        if (raw) {
          var p = JSON.parse(raw);
          Object.keys(DEFAULT_PERMS).forEach(function (s) {
            if (p && p[s] && typeof p[s] === 'object') {
              SCOPES.forEach(function (sc) { d[s][sc] = !!p[s][sc]; });
            }
          });
        }
      } catch (e) {}
      return d;
    }
    function save() { try { storage.setItem(key, JSON.stringify(data)); } catch (e) {} }
    function fire(ev) { if (typeof opts.onChange === 'function') { try { opts.onChange(ev); } catch (e) {} } }
    function get(source, scope) { return !!(data[source] && data[source][scope]); }
    function set(source, scope, val) {
      if (!data[source] || SCOPES.indexOf(scope) < 0) return false;
      var b = !!val;
      if (data[source][scope] === b) return true;
      data[source][scope] = b;
      save();
      fire({ action: 'set', source: source, scope: scope, value: b });
      return true;
    }
    function master(source, on) {
      if (!DEFAULT_PERMS[source]) return false;
      var target = on ? DEFAULT_PERMS[source] : { navigate: false, settings: false, operate: false };
      SCOPES.forEach(function (sc) { data[source][sc] = !!target[sc]; });
      save();
      fire({ action: 'master', source: source, value: !!on });
      return true;
    }
    function isMaster(source) {
      if (!data[source]) return false;
      return SCOPES.some(function (sc) { return !!data[source][sc]; });
    }
    function check(source, cmd) {
      if (!cmd) return { ok: false, reason: '未知指令' };
      if (cmd.permToggle) return { ok: true, reason: '' };
      var perm = cmd.perm || 'operate';
      var scope = perm === 'scene' ? 'operate' : perm;
      if (SCOPES.indexOf(scope) < 0) scope = 'operate';
      if (get(source, scope)) return { ok: true, reason: '' };
      var srcLabel = SOURCE_LABELS[source] || source;
      var scopeLabel = SCOPE_LABELS[scope] || scope;
      var hint = '当前「' + srcLabel + '」未开启「' + scopeLabel + '」权限，无法执行“' + (cmd.title || cmd.id) + '”。可在 设置 → 交互权限 中开启';
      if (source === 'voice') hint += '，或说“开启语音设置权限”。';
      else if (source === 'gesture') hint += '（手势面板勾选“允许手势触发指令 / 允许手势修改设置”）。';
      else hint += '，或说“开启文字指令权限”。';
      return { ok: false, reason: hint, source: source, scope: scope };
    }
    function describe() { return clonePerms(data); }
    return {
      get: get, set: set, master: master, isMaster: isMaster, check: check,
      describe: describe,
      _data: function () { return data; },
      _reload: function () { data = load(); }
    };
  }

  /* ---------------- 后端语义能力目录映射（backend commandId -> 前端执行器） ---------------- */
  /* 能力目录由服务端 intent.c 固定提供；前端建立映射，负责权限校验与确认后真实执行 */
  var BACKEND_CATALOG_IDS = [
    'nav.cases', 'nav.persons', 'nav.evidence', 'nav.documents', 'nav.deadlines',
    'nav.properties', 'nav.agents', 'nav.meetings', 'nav.audit', 'nav.assistant',
    'settings.open', 'settings.save',
    'scene3d.open', 'scene3d.close', 'scene3d.fullscreen', 'scene3d.quality', 'scene3d.plan',
    'scene3d.measure', 'scene3d.align', 'scene3d.section', 'scene3d.ortho', 'scene3d.exportView',
    'scene3d.gesture', 'scene3d.voice', 'scene3d.env', 'scene3d.persona',
    'voice.listen', 'voice.call',
    'perm.set',
    'audit.verify', 'eval.run', 'case.review.run', 'case.review.start', 'agent.tick',
    'agent.proposals.open', 'kg.open',
    'export.case.pdf', 'export.case.ofd', 'export.trace.pdf',
    'scan.merge'
  ];

  /* 与 intent.c 的 params schema 保持一致（用于面板表单与执行前真实校验） */
  var INTENT_PARAM_SCHEMAS = {
    'settings.open': {
      group: { type: 'string', enum: ['common', 'deepseek', 'voice', 'vision', 'recon', 'sync', 'permissions', 'advanced'], required: false, description: '设置分类' }
    },
    'scene3d.fullscreen': { on: { type: 'boolean', required: true, description: '是否全屏' } },
    'scene3d.quality': { mode: { type: 'string', enum: ['splat', 'point'], required: true, description: '渲染模式' } },
    'scene3d.plan': { mode: { type: 'string', enum: ['floor', 'heat', 'schematic'], required: true, description: '平面图模式' } },
    'scene3d.measure': { mode: { type: 'string', enum: ['distance', 'area', 'angle', 'height'], required: true, description: '测量类型' } },
    'scene3d.gesture': { on: { type: 'boolean', required: true, description: '是否开启手势控制' } },
    'scene3d.voice': { on: { type: 'boolean', required: true, description: '是否开启三维语音控制' } },
    'voice.listen': { on: { type: 'boolean', required: true, description: '是否开启语音聆听' } },
    'voice.call': { on: { type: 'boolean', required: true, description: '是否开启实时通话' } },
    'perm.set': {
      source: { type: 'string', enum: ['voice', 'text', 'gesture'], required: true, description: '输入来源' },
      scope: { type: 'string', enum: ['navigate', 'settings', 'operate'], required: true, description: '作用范围' },
      value: { type: 'boolean', required: true, description: '是否允许' }
    },
    'case.review.run': { case_id: { type: 'string', required: false, description: '案件 id 或案号' } },
    'case.review.start': { case_id: { type: 'string', required: false, description: '案件 id 或案号' } },
    'agent.proposals.open': { case_id: { type: 'string', required: false, description: '按案件过滤提案' } },
    'kg.open': { case_id: { type: 'string', required: false, description: '案件 id 或案号' } },
    'export.case.pdf': {
      case_id: { type: 'string', required: false, description: '案件 id 或案号' },
      type: { type: 'string', required: false, description: '导出文书类型（可选）' }
    },
    'export.case.ofd': {
      case_id: { type: 'string', required: false, description: '案件 id 或案号' },
      type: { type: 'string', required: false, description: '导出文书类型（可选）' }
    },
    'export.trace.pdf': { case_id: { type: 'string', required: false, description: '案件 id 或案号' } },
    'scan.merge': { session_id: { type: 'string', required: false, description: '扫描会话 id' } },
    /* 户型图/匹配/透明/动态还原/视角/标注 */
    'scene3d.floorplanTab': { tab: { type: 'string', enum: ['edit', 'match'], required: true, description: '页签' } },
    'scene3d.matchAdjust': {
      drot: { type: 'number', required: false }, dscale: { type: 'number', required: false },
      dtx: { type: 'number', required: false }, dtz: { type: 'number', required: false },
      rot: { type: 'number', required: false }, scale: { type: 'number', required: false },
      tx: { type: 'number', required: false }, tz: { type: 'number', required: false },
      reset: { type: 'boolean', required: false }
    },
    'scene3d.alpha': {
      target: { type: 'string', enum: ['wall', 'floor'], required: false },
      alpha: { type: 'number', required: true }
    },
    'scene3d.focusRoom': { name: { type: 'string', required: false }, unfocus: { type: 'boolean', required: false } },
    'scene3d.reenact': { action: { type: 'string', enum: ['play', 'stop', 'clear'], required: false }, script: { type: 'object', required: false } },
    'scene3d.camera': {
      yaw: { type: 'number', required: false }, pitch: { type: 'number', required: false }, dist: { type: 'number', required: false },
      dyaw: { type: 'number', required: false }, dpitch: { type: 'number', required: false }, ddist: { type: 'number', required: false },
      reset: { type: 'boolean', required: false }
    },
    'scene3d.annotate': {
      kind: { type: 'string', required: true }, label: { type: 'string', required: true }, note: { type: 'string', required: false },
      x: { type: 'number', required: false }, y: { type: 'number', required: false }, z: { type: 'number', required: false }
    },
    'settings.set': { key: { type: 'string', required: true }, value: { type: 'string', required: true } },
    /* 会议/审讯/期限/合规/图谱/抓捕/装备/系统/智能体等后端动作 */
    'meeting.utterance.add': { meeting_id: { type: 'string', required: true }, text: { type: 'string', required: true }, speaker: { type: 'integer', required: false } },
    'meeting.delete': { id: { type: 'string', required: true } },
    'interrogation.analyze': { meeting_id: { type: 'string', required: true }, focus: { type: 'string', required: false } },
    'interrogation.qc': { meeting_id: { type: 'string', required: false }, case_id: { type: 'string', required: false }, run: { type: 'boolean', required: false } },
    'deadline.extend': { id: { type: 'string', required: true }, days: { type: 'integer', required: true }, reason: { type: 'string', required: false } },
    'compliance.bundle': { case_id: { type: 'string', required: false } },
    'compliance.verify': { case_id: { type: 'string', required: false } },
    'case.review.cancel': { case_id: { type: 'string', required: false } },
    'kg.search': { case_id: { type: 'string', required: false }, q: { type: 'string', required: true } },
    'kg.rebuild': { case_id: { type: 'string', required: false } },
    'kg.conflicts': { case_id: { type: 'string', required: false } },
    'kg.resolve': { id: { type: 'string', required: true }, choose: { type: 'string', enum: ['old', 'new'], required: false } },
    'capture.sessions': { case_id: { type: 'string', required: false } },
    'capture.session.create': { case_id: { type: 'string', required: false }, title: { type: 'string', required: false } },
    'capture.session.close': { id: { type: 'string', required: true } },
    'capture.dossier': { session_id: { type: 'string', required: false } },
    'capture.package.export': { session_id: { type: 'string', required: false } },
    'device.list': {},
    'device.command': { device: { type: 'string', required: true }, action: { type: 'string', required: true }, params: { type: 'object', required: false } },
    'push.send': { title: { type: 'string', required: false }, text: { type: 'string', required: true } },
    'system.health': {},
    'system.backup': {},
    'system.restore': { id: { type: 'string', required: false } },
    'agent.rollback': { id: { type: 'string', required: true } },
    'agent.run': { case_id: { type: 'string', required: false }, agent: { type: 'string', required: false }, input: { type: 'string', required: false }, reason: { type: 'string', required: false } },
    'agent.reflect': { case_id: { type: 'string', required: false } },
    'linkage.analyze': { case_id: { type: 'string', required: false } },
    'forensics.plugins': {},
    'recon.list': { case_id: { type: 'string', required: false } },
    'scan.sessions': { case_id: { type: 'string', required: false } },
    'export.trace.ofd': { case_id: { type: 'string', required: false } }
  };

  /* 设置分组 -> 实际 DOM 分组元素（settings.open 的 group 参数） */
  var SETTINGS_GROUPS = {
    common: { el: 'setGroupCommon', label: '豆包语音（Seeduplex 全双工）', localCmd: 'settings.open' },
    deepseek: { el: 'setGroupAi', label: 'DeepSeek（文字模型 · 视觉/人脸复用）', localCmd: 'settings.ai' },
    voice: { el: 'setGroupCommon', label: '豆包语音（Seeduplex 全双工）', localCmd: 'settings.voice' },
    vision: { el: 'setGroupAi', label: 'DeepSeek（视觉与人脸复用）', localCmd: 'settings.vision' },
    recon: { el: 'setGroupAi', label: 'DeepSeek（视觉 / 人脸 / 重建复用）', localCmd: 'settings.advanced' },
    sync: { el: 'setGroupSecurity', label: '安全 · 同步令牌', localCmd: null },
    permissions: { el: 'setGroupPerm', label: '交互权限（语音 / 文字 / 手势）', localCmd: null },
    advanced: { el: 'setGroupAi', label: 'DeepSeek（高级 / 视觉复用）', localCmd: 'settings.advanced' }
  };
  function settingsGroupInfo(group) {
    var key = String(group || 'common');
    if (SETTINGS_GROUPS[key]) return { key: key, el: SETTINGS_GROUPS[key].el, label: SETTINGS_GROUPS[key].label, localCmd: SETTINGS_GROUPS[key].localCmd };
    return { key: 'common', el: SETTINGS_GROUPS.common.el, label: SETTINGS_GROUPS.common.label, localCmd: SETTINGS_GROUPS.common.localCmd };
  }

  var REMOTE_GROUP_FALLBACK = {
    navigate: '导航与页面切换', settings: '系统设置', scene3d: '现场三维', voice: '语音控制',
    permissions: '权限管理', system: '系统与智能体', export: '导出与卷宗', scan: '现场扫描融合'
  };
  function remoteGroupTitle(group, categories) {
    var g = String(group || '');
    if (Array.isArray(categories)) {
      for (var i = 0; i < categories.length; i++) {
        if (categories[i] && categories[i].id === g && categories[i].title) return String(categories[i].title);
      }
    }
    return REMOTE_GROUP_FALLBACK[g] || g || '其他';
  }

  /* backendCommandId -> 前端执行描述：
   *  - cmdId / cmdIdBy(params)：复用已注册的前端指令（真实执行入口）
   *  - custom：需要参数/上下文/多步 UI 交互的自定义执行器（defaultRunCustom） */
  var BACKEND_MAP = {
    'nav.cases': { cmdId: 'nav.cases' },
    'nav.persons': { cmdId: 'nav.persons' },
    'nav.evidence': { cmdId: 'nav.evidence' },
    'nav.documents': { cmdId: 'nav.documents' },
    'nav.deadlines': { cmdId: 'nav.deadlines' },
    'nav.properties': { cmdId: 'nav.properties' },
    'nav.agents': { cmdId: 'nav.agents' },
    'nav.meetings': { cmdId: 'nav.meetings' },
    'nav.audit': { cmdId: 'nav.audit' },
    'nav.assistant': { cmdId: 'nav.assistant' },

    'settings.open': { custom: 'settingsOpen', permCmdId: 'settings.open', perm: 'settings', title: '打开设置面板' },
    'settings.save': { cmdId: 'settings.save' },

    'scene3d.open': { cmdId: 'scene.open' },
    'scene3d.close': { cmdId: 'scene.close' },
    'scene3d.fullscreen': {
      cmdIdBy: function (p) { return (p && p.on === false) ? 'scene.fullscreen.off' : 'scene.fullscreen.on'; },
      permCmdId: 'scene.fullscreen.on', title: '切换全屏'
    },
    'scene3d.quality': {
      cmdIdBy: function (p) { return (p && p.mode === 'point') ? 'scene.quality.smooth' : 'scene.quality.hd'; },
      permCmdId: 'scene.quality.hd', title: '切换画质模式'
    },
    'scene3d.plan': { custom: 'scenePlan', permCmdId: 'scene.plan', perm: 'scene', title: '切换平面图' },
    'scene3d.measure': {
      cmdIdBy: function (p) {
        var m = String((p && p.mode) || 'distance');
        return ({ distance: 'scene.measure.distance', area: 'scene.measure.area', angle: 'scene.measure.angle', height: 'scene.measure.height' })[m] || 'scene.measure.distance';
      },
      permCmdId: 'scene.measure', title: '三维测量'
    },
    'scene3d.align': { cmdId: 'scene.align' },
    'scene3d.section': { cmdId: 'scene.section' },
    'scene3d.ortho': { cmdId: 'scene.section', title: '正射视图（剖面/正射面板）' },
    'scene3d.exportView': { cmdId: 'scene.export.view' },
    'scene3d.gesture': {
      cmdIdBy: function (p) { return (p && p.on === false) ? 'interact.gesture.off' : 'interact.gesture.on'; },
      permCmdId: 'interact.gesture.on', title: '开关手势控制'
    },
    'scene3d.voice': {
      cmdIdBy: function (p) { return (p && p.on === false) ? 'scene.voice.off' : 'scene.voice.on'; },
      permCmdId: 'scene.voice.on', title: '开关三维语音控制'
    },
    'scene3d.env': { cmdId: 'scene.env' },
    'scene3d.persona': { cmdId: 'scene.persona' },

    /* 户型图 / 区域匹配 / 透明 / 动态还原 / 视角 / 标注：统一走现场语义执行器 uiDo */
    'scene3d.floorplan': { custom: 'uiAction', uiAction: 'open_floorplan', permCmdId: 'scene.plan', perm: 'scene', title: '打开户型图面板' },
    'scene3d.floorplanTab': { custom: 'uiAction', uiAction: 'switch_tab', permCmdId: 'scene.plan', perm: 'scene', title: '切换户型图页签' },
    'scene3d.floorplanSave': { custom: 'uiAction', uiAction: 'save_floorplan', permCmdId: 'scene.plan', perm: 'scene', title: '保存户型' },
    'scene3d.matchAuto': { custom: 'uiAction', uiAction: 'auto_align', permCmdId: 'scene.align', perm: 'scene', title: '户型自动对齐' },
    'scene3d.matchAdjust': { custom: 'uiAction', uiAction: 'set_match', permCmdId: 'scene.align', perm: 'scene', title: '微调对齐' },
    'scene3d.matchSave': { custom: 'uiAction', uiAction: 'save_match', permCmdId: 'scene.align', perm: 'scene', title: '保存区域匹配' },
    'scene3d.alpha': {
      custom: 'uiAction',
      uiActionBy: function (p) { return (p && p.target === 'floor') ? 'set_floor_alpha' : 'set_wall_alpha'; },
      permCmdId: 'scene.plan', perm: 'scene', title: '调整户型透明'
    },
    'scene3d.focusRoom': {
      custom: 'uiAction',
      uiActionBy: function (p) { return (p && (p.unfocus || !p.name)) ? 'unfocus_room' : 'focus_room'; },
      permCmdId: 'scene.plan', perm: 'scene', title: '聚焦房间'
    },
    'scene3d.reenact': {
      custom: 'uiAction',
      uiActionBy: function (p) {
        var a = String((p && p.action) || 'play');
        return a === 'stop' ? 'reenact_stop' : (a === 'clear' ? 'reenact_clear' : 'reenact_play');
      },
      permCmdId: 'scene.plan', perm: 'scene', title: '动态现场还原'
    },
    'scene3d.camera': { custom: 'uiAction', uiAction: 'set_camera', permCmdId: 'scene.open', perm: 'scene', title: '调整三维视角' },
    'scene3d.annotate': { custom: 'uiAction', uiAction: 'add_annotation', permCmdId: 'scene.open', perm: 'scene', title: '添加现场标注' },
    'settings.set': { custom: 'settingsSet', perm: 'settings', title: '修改单项设置' },

    /* 会议/审讯/期限/合规/知识图谱/抓捕/装备/系统/智能体/取证等：统一走后端动作（写操作由后端提案/审计链处理） */
    'meeting.utterance.add': { custom: 'dataAction', action: 'meeting.addUtterance', perm: 'operate', title: '添加会议发言' },
    'meeting.delete': { custom: 'dataAction', action: 'meeting.delete', perm: 'operate', title: '删除会议' },
    'interrogation.analyze': { custom: 'dataAction', action: 'interrogation.analyze', perm: 'operate', title: '审讯分析' },
    'interrogation.qc': { custom: 'dataAction', perm: 'operate', title: '审讯质控', actionBy: function (p) { return (p && p.run) ? 'interrogation.qc.run' : 'interrogation.qc'; } },
    'deadline.extend': { custom: 'dataAction', action: 'deadline.extend', perm: 'operate', title: '延期期限' },
    'compliance.bundle': { custom: 'dataAction', action: 'compliance.bundle', perm: 'operate', title: '导出合规包' },
    'compliance.verify': { custom: 'dataAction', action: 'compliance.verify', perm: 'operate', title: '校验合规材料' },
    'case.review.cancel': { custom: 'dataAction', action: 'case.review.cancel', perm: 'operate', title: '取消卷宗审查' },
    'kg.search': { custom: 'dataAction', action: 'kg.search', perm: 'operate', title: '搜索知识图谱' },
    'kg.rebuild': { custom: 'dataAction', action: 'kg.rebuild', perm: 'operate', title: '重建知识图谱' },
    'kg.conflicts': { custom: 'dataAction', action: 'kg.conflicts', perm: 'operate', title: '查看图谱冲突' },
    'kg.resolve': { custom: 'dataAction', action: 'kg.resolve', perm: 'operate', title: '裁决图谱冲突' },
    'capture.sessions': { custom: 'dataAction', action: 'capture.sessions', perm: 'operate', title: '查看抓捕会话' },
    'capture.session.create': { custom: 'dataAction', action: 'capture.session.create', perm: 'operate', title: '新建抓捕会话' },
    'capture.session.close': { custom: 'dataAction', action: 'capture.session.close', perm: 'operate', title: '关闭抓捕会话' },
    'capture.dossier': { custom: 'dataAction', action: 'capture.dossier', perm: 'operate', title: '生成抓捕卷宗' },
    'capture.package.export': { custom: 'dataAction', action: 'capture.package.export', perm: 'operate', title: '导出抓捕包' },
    'device.list': { custom: 'dataAction', action: 'device.list', perm: 'operate', title: '列出警用装备' },
    'device.command': { custom: 'dataAction', action: 'device.command', perm: 'operate', title: '控制警用装备' },
    'push.send': { custom: 'dataAction', action: 'push.send', perm: 'operate', title: '发送主动提醒' },
    'system.health': { custom: 'dataAction', action: 'system.health', perm: 'operate', title: '系统健康' },
    'system.backup': { custom: 'dataAction', action: 'system.backup', perm: 'operate', title: '系统备份' },
    'system.restore': { custom: 'dataAction', action: 'system.restore', perm: 'operate', title: '系统恢复' },
    'agent.rollback': { custom: 'dataAction', action: 'agent.rollback', perm: 'operate', title: '回滚检查点' },
    'agent.run': { custom: 'dataAction', action: 'agent.run', perm: 'operate', title: '运行编排' },
    'agent.reflect': { custom: 'dataAction', action: 'agent.reflect', perm: 'operate', title: '智能体反思' },
    'linkage.analyze': { custom: 'dataAction', action: 'linkage.analyze', perm: 'operate', title: '关联分析' },
    'forensics.plugins': { custom: 'dataAction', action: 'forensics.plugins', perm: 'operate', title: '取证插件列表' },
    'recon.list': { custom: 'dataAction', action: 'recon.list', perm: 'operate', title: '重建任务列表' },
    'scan.sessions': { custom: 'dataAction', action: 'scan.sessions', perm: 'operate', title: '扫描会话列表' },
    'export.trace.ofd': { custom: 'dataAction', action: 'trace.export.ofd', perm: 'operate', title: '导出推理链OFD' },

    'voice.listen': {
      cmdIdBy: function (p) { return (p && p.on === false) ? 'interact.voice.listen.off' : 'interact.voice.listen.on'; },
      permCmdId: 'interact.voice.listen.on', title: '开关语音聆听'
    },
    'voice.call': {
      cmdIdBy: function (p) { return (p && p.on === false) ? 'interact.call.stop' : 'interact.call.start'; },
      permCmdId: 'interact.call.start', title: '开关实时语音通话'
    },

    'perm.set': { custom: 'permSet', perm: 'settings', permToggle: true, title: '设置操作权限' },

    'audit.verify': { cmdId: 'case.audit.verify' },
    'eval.run': { cmdId: 'eval.run' },
    'case.review.run': { custom: 'caseReview', reviewMode: 'fast', perm: 'operate', title: '运行卷宗审查' },
    'case.review.start': { custom: 'caseReview', reviewMode: 'ocr', perm: 'operate', title: '启动卷宗OCR审查' },
    'agent.tick': { custom: 'agentTick', perm: 'operate', title: '触发自动编排巡检' },
    'agent.proposals.open': { custom: 'agentProposals', perm: 'navigate', title: '打开提案中心' },
    'kg.open': { custom: 'kgOpen', perm: 'navigate', title: '打开知识图谱' },

    'export.case.pdf': { custom: 'caseExport', exportKind: 'pdf', permCmdId: 'case.export.pdf', perm: 'operate', title: '导出案件PDF' },
    'export.case.ofd': { custom: 'caseExport', exportKind: 'ofd', permCmdId: 'case.export.ofd', perm: 'operate', title: '导出案件OFD' },
    'export.trace.pdf': { custom: 'caseExport', exportKind: 'trace_pdf', perm: 'operate', title: '导出推理链PDF' },

    'scan.merge': { custom: 'scanMerge', perm: 'operate', title: '融合现场扫描片段' }
  };
  /* xz-modules-auto: 全量语义模块（与后端 xz_module_actions.inc 同步） */
  (function () {
    var MODS = {"actions.suggest": "下一步行动建议", "ask.case": "案件智能问答", "audit.pilot": "案卷巡检（智能审查）", "autopilot.plan": "Auto-Pilot 智能编排规划", "autopilot.run": "Auto-Pilot 智能编排执行", "brief.generate": "案件简报生成", "casefile.audit": "案件终检/卷宗终检", "casefile.build": "卷宗组卷", "clues.add": "线索写入", "clues.clear": "线索清理", "clues.list": "线索列表", "crosscam.link": "跨摄像头轨迹串联", "custody.audit": "证据保管链审计", "deadline.watch": "法定期限督办", "doc.check": "文书合规校验", "docgen.draft": "文书草稿生成", "edata.analyze": "电子数据分析", "events.ingest": "事件归集入库", "evidence.gaps": "待补证据分析", "files.route": "文件智能分拣", "graph.reason": "知识图谱推理", "interrog.guard": "讯问合规检查", "interview.outline": "询问/讯问提纲生成", "memory.ingest": "记忆沉淀写入", "memory.search": "长期记忆检索", "mocktrial.run": "审查起诉预演（模拟法庭）", "multimodal.understand": "多模态融合理解", "nlu.parse": "语义解析（NLU）", "pattern.link": "跨案手法碰撞", "proactive.ack": "主动提醒确认", "proactive.scan": "主动提醒扫描", "qtree.build": "讯问追问树生成", "recon.qa": "三维重建质检", "recon.register": "重建证据登记", "search.smart": "智能检索", "sign.lang": "手语译写（文字→手语语序）", "spacetime.check": "时空轨迹可达性核验", "swarm.debate": "蜂群多角色专案组研判", "sync.conflicts": "同步冲突检测", "sync.resolve": "同步冲突解决", "testimony.contradict": "陈述矛盾比对", "timeline.build": "案件时间线重建", "transcript.action": "询问记录操作", "agent.orchestrate": "多 Agent 协同编排运行", "sigloc.solve": "信号定位解算", "sigloc.nl": "自然语言信号定位", "sigloc.scans": "信号扫描记录", "sigloc.estimates": "信号定位结果", "sigloc.anchors": "信号锚点列表", "sigloc.fingerprints": "信号指纹列表", "testimony.verify": "证言核验（证言×现场3D）", "testimony.scene": "证言场景核验", "omni.ask": "全能中枢问答", "surveil.capabilities": "监控视频分析能力", "portrait.ai_features": "模拟画像：口述/描述抽取结构化特征", "portrait.list": "模拟画像：画像/还原图列表", "portrait.get": "模拟画像：读取画像详情", "portrait.ai_image": "模拟画像：AI 写实画像", "portrait.ai_refine": "模拟画像：AI 精修（拼图→写实）", "portrait.scene_recon": "模拟画像：现场瞬间还原图（多人/多物/环境）", "portrait.save": "模拟画像：保存画像/还原图入案件", "portrait.delete": "模拟画像：删除画像", "portrait.config": "模拟画像：图像生成配置"};
    var GEN = { __pass: true, case_id: { type: 'string', required: false }, input: { type: 'string', required: false }, question: { type: 'string', required: false }, text: { type: 'string', required: false }, focus: { type: 'string', required: false }, mode: { type: 'string', required: false }, kind: { type: 'string', required: false }, title: { type: 'string', required: false }, limit: { type: 'number', required: false }, days: { type: 'number', required: false }, reason: { type: 'string', required: false }, query: { type: 'string', required: false }, include: { type: 'string', required: false }, force: { type: 'boolean', required: false }, agents: { type: 'array', required: false }, profile: { type: 'string', required: false }, id: { type: 'string', required: false }, target_type: { type: 'string', required: false }, name: { type: 'string', required: false }, description: { type: 'string', required: false }, as_evidence: { type: 'boolean', required: false }, sketch_id: { type: 'string', required: false } };
    Object.keys(MODS).forEach(function (id) {
      try { INTENT_PARAM_SCHEMAS[id] = GEN; } catch (e1) {}
      try { BACKEND_MAP[id] = { custom: 'dataAction', action: id, perm: 'operate', title: MODS[id] }; } catch (e2) {}
    });
  })();

  function describeBackendCommand(backendId, params) {
    var id = String(backendId || '');
    var def = BACKEND_MAP[id];
    if (!def) return { ok: false, backendId: id, error: '未知的后端指令：' + id };
    var cmdId = null;
    if (typeof def.cmdIdBy === 'function') {
      try { cmdId = def.cmdIdBy(params || {}); } catch (e) { cmdId = null; }
    } else if (def.cmdId) {
      cmdId = def.cmdId;
    }
    if (!cmdId && !def.custom) return { ok: false, backendId: id, error: '指令映射无效：' + id };
    return {
      ok: true,
      backendId: id,
      cmdId: cmdId,
      custom: def.custom || null,
      permCmdId: def.permCmdId || cmdId || null,
      perm: def.perm || null,
      permToggle: !!def.permToggle,
      title: def.title || id,
      requiresConfirm: !!def.requiresConfirm,
      risk: def.risk || null,
      reviewMode: def.reviewMode || null,
      exportKind: def.exportKind || null,
      /* 自定义执行器（dataAction / uiAction）需要的字段，必须透传给 runCustom */
      action: def.action || null,
      actionBy: (typeof def.actionBy === 'function') ? def.actionBy : null,
      uiAction: def.uiAction || null,
      uiActionBy: (typeof def.uiActionBy === 'function') ? def.uiActionBy : null
    };
  }

  /* 参数校验：与后端 ValidateParams 同规则（未知字段忽略；类型/enum 不合法或必填缺失则失败） */
  function validateBackendParams(backendId, params) {
    var schema = INTENT_PARAM_SCHEMAS[String(backendId || '')] || {};
    var src = (params && typeof params === 'object' && !Array.isArray(params)) ? params : {};
    var out = {};
    var errors = [];
    Object.keys(schema).forEach(function (name) {
      if (name.charAt(0) === '_') return;
      var def = schema[name] || {};
      var val = Object.prototype.hasOwnProperty.call(src, name) ? src[name] : undefined;
      if (val === undefined || val === null) {
        if (def.required) errors.push(name + ' 为必填参数');
        return;
      }
      var type = def.type || 'string';
      var okType = true;
      if (type === 'string') okType = (typeof val === 'string') && val.length <= 400;
      else if (type === 'boolean') okType = (typeof val === 'boolean');
      else if (type === 'number') okType = (typeof val === 'number') && isFinite(val);
      else if (type === 'integer') okType = (typeof val === 'number') && isFinite(val) && Math.floor(val) === val;
      if (!okType) { errors.push(name + ' 类型错误（应为 ' + type + '）'); return; }
      if (Array.isArray(def.enum) && def.enum.indexOf(val) < 0) {
        errors.push(name + ' 取值不在枚举范围（' + def.enum.join('/') + '）');
        return;
      }
      out[name] = val;
    });
    if (schema.__pass) {
      Object.keys(src).forEach(function (name) {
        if (Object.prototype.hasOwnProperty.call(schema, name)) return;
        if (!/^[a-zA-Z_][a-zA-Z0-9_]*$/.test(name)) return;
        var val = src[name];
        if (val === undefined || val === null) return;
        if (typeof val === 'string' && val.length <= 2000) out[name] = val;
        else if (typeof val === 'number' && isFinite(val)) out[name] = val;
        else if (typeof val === 'boolean') out[name] = val;
        else if (Array.isArray(val) && val.length <= 32 && val.every(function (x) { return typeof x === 'string' && x.length <= 80; })) out[name] = val;
      });
    }
    if (errors.length) return { ok: false, errors: errors, value: null };
    return { ok: true, errors: [], value: out };
  }

  /* 远端能力搜索打分（id / title / description / 中文分组） */
  function scoreRemoteCapability(query, remote) {
    if (!remote) return 0;
    var raw = String(query == null ? '' : query).trim();
    if (!raw) return 0;
    var q = canonQuery(raw);
    if (!q) return 0;
    var best = 0;
    function consider(text, weight) {
      var c = canonText(String(text == null ? '' : text));
      if (!c) return;
      var s = scorePair(q, c);
      if (q.length >= 2 && c.indexOf(q) >= 0) s = Math.max(s, 75 + Math.min(15, q.length));
      if (s > 0) best = Math.max(best, Math.min(100, s + (weight || 0)));
    }
    consider(remote.id, 0.5);
    consider(remote.title, 2);
    if (String(q).length >= 2) consider(remote.description, 0);
    consider(remoteGroupTitle(remote.group), 0);
    return Math.max(0, Math.round(best * 10) / 10);
  }

  /* ---------------- 指令总线 XZCmd 核心 ---------------- */
  var CONFIRM_RE = /^(确认|确定|是的|是|好|好的|执行|可以|同意|confirm|yes|y|ok)$/;
  var CANCEL_RE = /^(取消|不用了|算了|不|否|不要|放弃|别执行|cancel|no|n)$/;
  var GROUP_ORDER = ['最近使用', '导航', '场景3D', '设置', '交互', '案件与证据', '权限', '其他'];

  /* ---------------- 语义解析（resolve）默认依赖与自定义执行器 ---------------- */
  function withTimeout(promise, ms) {
    return new Promise(function (resolve, reject) {
      var done = false;
      var timer = setTimeout(function () {
        if (done) return;
        done = true;
        reject(new Error('timeout'));
      }, ms > 0 ? ms : 1);
      Promise.resolve(promise).then(function (v) {
        if (done) return;
        done = true;
        clearTimeout(timer);
        resolve(v);
      }, function (e) {
        if (done) return;
        done = true;
        clearTimeout(timer);
        reject(e);
      });
    });
  }
  function parseBridgeJson(v) {
    if (v && typeof v === 'object') return v;
    if (typeof v === 'string') {
      var s = v.trim();
      if (!s) return null;
      try {
        var o = JSON.parse(s);
        return (o && typeof o === 'object') ? o : null;
      } catch (e) { return null; }
    }
    return null;
  }
  function rawBridgeCall(actionName, args) {
    var b = null;
    try { if (typeof bridge !== 'undefined' && bridge && typeof bridge.call === 'function') b = bridge; } catch (e) {}
    if (!b) { try { if (root && root.bridge && typeof root.bridge.call === 'function') b = root.bridge; } catch (e) {} }
    if (!b) return Promise.reject(new Error('WebView2 消息桥不可用'));
    return b.call('action', actionName, JSON.stringify(args || {}));
  }
  function defaultCallAction(actionName, args) {
    return rawBridgeCall(actionName, args);
  }
  function defaultIsLogged() {
    try { return !(typeof loggedIn !== 'undefined' && loggedIn === false); } catch (e) { return true; }
  }
  function defaultCollectContext() {
    var ctx = {};
    try { if (typeof currentKey !== 'undefined' && currentKey) ctx.page = String(currentKey); } catch (e) {}
    var detailShown = true;
    try {
      if (typeof document !== 'undefined') {
        var dl = document.getElementById('detailLayer');
        detailShown = !!(dl && dl.classList && dl.classList.contains('show'));
      }
    } catch (e) {}
    var det = null;
    try { det = (root && root.__xzDetail) ? root.__xzDetail : null; } catch (e) {}
    if (det && det.id && detailShown) {
      ctx.detail_id = String(det.id);
      if (det.key) ctx.detail_key = String(det.key);
      if (det.key === 'cases' || det.case_id) ctx.case_id = String(det.case_id || det.id);
    }
    if (!ctx.case_id && IS_BROWSER) {
      try {
        var s3 = document.getElementById('s3Case');
        if (s3 && s3.value) ctx.case_id = String(s3.value);
      } catch (e) {}
      if (!ctx.case_id) {
        try {
          var ad = document.getElementById('agentDashCase');
          if (ad && ad.value) ctx.case_id = String(ad.value);
        } catch (e) {}
      }
    }
    return ctx;
  }
  function caseIdFromParamsAndContext(params, context) {
    if (params && typeof params === 'object' && params.case_id) return String(params.case_id);
    if (context && typeof context === 'object' && context.case_id) return String(context.case_id);
    return '';
  }
  async function waitForDomSelector(selector, timeoutMs) {
    if (typeof document === 'undefined') return null;
    var deadline = Date.now() + (timeoutMs || 2500);
    while (true) {
      var el = null;
      try { el = document.querySelector(selector); } catch (e) { el = null; }
      if (el) return el;
      if (Date.now() >= deadline) return null;
      await delay(60);
    }
  }
  async function ensureCaseDetailOpen(caseId, selector, timeoutMs) {
    if (!caseId) return { ok: false, reply: '缺少案件上下文：请先打开案件详情或指定案件 ID。' };
    if (typeof document === 'undefined') return { ok: false, reply: '案件详情仅在桌面界面可用。' };
    if (typeof xopenDetail !== 'function') return { ok: false, reply: '案件详情模块未加载。' };
    var det = null;
    try { det = root.__xzDetail || null; } catch (e) {}
    var layer = byId('detailLayer');
    var sameOpen = !!(layer && layer.classList.contains('show') && det && det.key === 'cases' && String(det.id) === String(caseId));
    if (!sameOpen) {
      try { if (typeof currentKey !== 'undefined' && currentKey !== 'cases') navTo('案件'); } catch (e) {}
      await delay(80);
      await xopenDetail(caseId);
      await delay(80);
    }
    if (selector) {
      try {
        if (typeof window !== 'undefined' && window.XZCaseDetailV2 && typeof window.XZCaseDetailV2.ensureSelector === 'function') {
          window.XZCaseDetailV2.ensureSelector(selector);
        }
      } catch (eEnsure) {}
      var el = await waitForDomSelector(selector, timeoutMs || 2500);
      if (!el) return { ok: false, reply: '案件详情面板未就绪（等待 ' + selector + ' 超时），请刷新后重试。' };
      return { ok: true, el: el };
    }
    return { ok: true, layer: byId('detailLayer') };
  }

  /* 自定义执行器：参数/上下文/多步 UI 交互的真实前端入口 */
  async function defaultRunCustom(map, step, ctx, env) {
    var params = (step && step.params) || {};
    var context = (ctx && ctx.context) || {};
    var custom = map && map.custom;
    if (custom === 'settingsOpen') {
      var info = settingsGroupInfo(params.group);
      openSettingsGroup(info.el);
      return '已打开设置面板（' + info.label + ' 分组）。';
    }
    if (custom === 'scenePlan') {
      var api = sceneApi();
      if (!api) return { ok: false, reply: '现场3D模块未加载。' };
      var wasOpen = sceneOpenNow();
      if (!wasOpen) api.open();
      try { api.plan.open(); } catch (e) {}
      var layer = byId('planLayer');
      if (layer && layer.classList.contains('show')) {
        var mode = params.mode ? String(params.mode) : 'floor';
        var tab = null;
        try { tab = document.querySelector('#planTabs button[data-mode="' + mode + '"]'); } catch (e) {}
        if (tab) { try { tab.click(); } catch (e2) {} }
        var modeText = ({ floor: '房屋平面图', heat: '环境热力图', schematic: '区域示意图' })[mode] || mode;
        return '已打开自动制图并切换到「' + modeText + '」。';
      }
      return wasOpen
        ? { ok: false, reply: '尚未加载三维模型，无法自动制图；请先选择案件并等待模型加载完成。' }
        : '已进入现场3D；模型加载完成后请再说“自动制图”。';
    }
    if (custom === 'permSet') {
      var src = params.source, scope = params.scope, value = params.value;
      if (['voice', 'text', 'gesture'].indexOf(src) < 0 || SCOPES.indexOf(scope) < 0 || typeof value !== 'boolean') {
        return { ok: false, reply: '权限参数无效：需要 source(voice/text/gesture)、scope(navigate/settings/operate)、value(布尔)。' };
      }
      var okSet = env.perm.set(src, scope, value);
      if (!okSet) return { ok: false, reply: '权限设置失败（未知来源或范围）。' };
      return '已' + (value ? '开启' : '关闭') + '「' + (SOURCE_LABELS[src] || src) + ' · ' + (SCOPE_LABELS[scope] || scope) + '」权限。';
    }
    if (custom === 'caseExport') {
      var kind = map.exportKind || 'pdf';
      var selectors = kind === 'trace_pdf' ? 'button[data-cmp="trace_pdf"]' : ('button[data-cmp="' + kind + '"]');
      var labels = { pdf: '案件 PDF/A', ofd: '案件 OFD', trace_pdf: '推理链 PDF' };
      var caseId = (step && step.caseId) || params.case_id || (context && context.case_id) || '';
      if (!caseId) return { ok: false, reply: '请先打开案件详情或指定案件 ID，再导出' + (labels[kind] || '') + '。' };
      var det = await ensureCaseDetailOpen(caseId, selectors, 3000);
      if (!det.ok) return det;
      try { det.el.click(); } catch (e) {
        return { ok: false, reply: '触发导出按钮失败：' + (e && e.message ? e.message : e) };
      }
      return '已触发导出' + (labels[kind] || '') + '（案件 ' + caseId + '），结果将显示在详情面板合规导出区。';
    }
    if (custom === 'caseReview') {
      var mode = map.reviewMode === 'ocr' ? 'ocr' : 'fast';
      var selector = mode === 'ocr' ? '.cr-btn-ocr' : '.cr-btn-fast';
      var cid = (step && step.caseId) || params.case_id || (context && context.case_id) || '';
      if (!cid) return { ok: false, reply: '请先打开案件详情或指定案件 ID，再运行卷宗审查。' };
      var reviewDet = await ensureCaseDetailOpen(cid, selector, 3000);
      if (!reviewDet.ok) return reviewDet;
      if (reviewDet.el.disabled) {
        return '案件 ' + cid + ' 的卷宗审查任务正在进行中，请等待当前任务完成。';
      }
      try { reviewDet.el.click(); } catch (e) {
        return { ok: false, reply: '触发卷宗审查失败：' + (e && e.message ? e.message : e) };
      }
      return mode === 'ocr'
        ? '已打开案件 ' + cid + ' 详情并启动批量 OCR 审查（case.review.start），进度见卷宗六维审查面板。'
        : '已打开案件 ' + cid + ' 详情并触发快速审查（case.review），结果见卷宗六维审查面板。';
    }
    if (custom === 'agentProposals') {
      if (!navTo('编排')) return { ok: false, reply: '未能切换到编排模块（请确认已登录）。' };
      await delay(180);
      var panel = byId('agentProposalPanel');
      if (!panel) return { ok: false, reply: '提案中心面板未就绪。' };
      try { if (panel.scrollIntoView) panel.scrollIntoView({ block: 'start', behavior: 'smooth' }); } catch (e) {}
      var rf = byId('agentProposalRefresh');
      if (rf) { try { rf.click(); } catch (e2) {} }
      return '已打开编排模块 · 智能体提案中心（待确认的写操作提案需人工批准后才会执行）。';
    }
    if (custom === 'kgOpen') {
      var kgCaseId = (step && step.caseId) || params.case_id || (context && context.case_id) || '';
      if (!kgCaseId) return { ok: false, reply: '请先打开案件详情或指定案件 ID，再打开知识图谱。' };
      var kgDet = await ensureCaseDetailOpen(kgCaseId, '.kg-panel', 3500);
      if (!kgDet.ok) return kgDet;
      try {
        var kgPanel = document.querySelector('#detailFields .kg-panel');
        if (kgPanel && kgPanel.scrollIntoView) kgPanel.scrollIntoView({ block: 'start', behavior: 'smooth' });
      } catch (e) {}
      return '已打开案件 ' + kgCaseId + ' 的详情并定位到知识图谱面板（kg.graph / kg.conflicts 真实加载）。';
    }
    if (custom === 'agentTick') {
      try {
        var tickRes = await env.callAction('agent.tick', {}, 20000);
        if (!tickRes || tickRes.ok === false) {
          return { ok: false, reply: '触发自动编排巡检失败：' + ((tickRes && (tickRes.message || tickRes.error)) || '后端未返回结果') };
        }
        var n = (tickRes.orchestrated !== undefined && tickRes.orchestrated !== null) ? tickRes.orchestrated : 0;
        return '已触发自动编排巡检：处理案件 ' + n + ' 个' + (tickRes.forced ? '（含强制执行）' : '') + '。';
      } catch (e) {
        return { ok: false, reply: '触发自动编排巡检失败：' + (e && e.message ? e.message : e) };
      }
    }
    if (custom === 'scanMerge') {
      var sessionId = params.session_id ? String(params.session_id) : '';
      var scanCaseId = (step && step.caseId) || (context && context.case_id) || '';
      try {
        if (!sessionId && scanCaseId) {
          var sr = await env.callAction('scan.sessions', { case_id: scanCaseId }, 15000);
          if (sr && sr.ok !== false) {
            var list = Array.isArray(sr.sessions) ? sr.sessions : (Array.isArray(sr.list) ? sr.list : []);
            for (var i = 0; i < list.length; i++) {
              var s = list[i];
              if (!s || !s.id) continue;
              var st = String(s.status || s.state || '').toLowerCase();
              if (!/^(done|closed|completed|finished|failed|error|cancelled|canceled|rejected)$/.test(st)) {
                sessionId = String(s.id);
                break;
              }
            }
            if (!sessionId && list.length && list[0] && list[0].id) sessionId = String(list[0].id);
          }
        }
      } catch (e) {}
      if (!sessionId) {
        return { ok: false, reply: '未找到可融合的现场扫描会话：请指定 session_id，或先打开案件详情确认扫描会话。' };
      }
      try {
        var mr = await env.callAction('scan.merge', { session_id: sessionId, force: false }, 60000);
        if (!mr || mr.ok === false) {
          return { ok: false, reply: '现场扫描融合失败：' + ((mr && (mr.message || mr.error)) || '后端未返回结果') };
        }
        var mp = '';
        if (mr.merged_points !== undefined) mp = '，融合点数 ' + mr.merged_points;
        else {
          try {
            var rr = typeof mr.result === 'string' ? JSON.parse(mr.result) : mr.result;
            if (rr && rr.merged_points !== undefined) mp = '，融合点数 ' + rr.merged_points;
          } catch (e2) {}
        }
        return '已执行现场扫描片段融合（会话 ' + sessionId + '）' + mp + (mr.message ? '：' + mr.message : '') + '。';
      } catch (e) {
        return { ok: false, reply: '现场扫描融合失败：' + (e && e.message ? e.message : e) };
      }
    }
    if (custom === 'uiAction') {
      var api = sceneApi();
      if (!api || !api.semantic || typeof api.semantic.uiDo !== 'function') {
        return { ok: false, reply: '现场模块未加载，无法执行该界面动作。' };
      }
      var act = map.uiAction || (typeof map.uiActionBy === 'function' ? map.uiActionBy(params) : '') || (params && params._action) || '';
      if (!act) return { ok: false, reply: '缺少界面动作定义。' };
      /* 打开类动作由 uiDo 自行处理现场3D 打开；透明/对齐等需先保证现场已开 */
      try {
        if (act !== 'open_floorplan' && act !== 'switch_tab' && act !== 'reenact_play') ensureScene();
      } catch (e0) {}
      try {
        var outMsg = await api.semantic.uiDo(act, params || {});
        return outMsg ? String(outMsg) : ('已执行界面动作：' + act);
      } catch (e) {
        return { ok: false, reply: '界面动作执行失败：' + (e && e.message ? e.message : e) };
      }
    }
    if (custom === 'dataAction') {
      var dact = (typeof map.actionBy === 'function') ? map.actionBy(params) : (map.action || '');
      dact = String(dact || '');
      if (!dact) return { ok: false, reply: '缺少后端动作名。' };
      try {
        var dar = await env.callAction(dact, params || {}, 30000);
        if (typeof dar === 'string') dar = parseBridgeJson(dar);
        /* 后端响应无法解析时不能当作成功，必须如实报告失败 */
        if (!dar || typeof dar !== 'object') {
          return { ok: false, reply: '执行「' + (map.title || dact) + '」失败：后端未返回可解析的结果（' + dact + '）' };
        }
        if (dar.ok === false || dar.ok === 0) {
          return { ok: false, reply: String(dar.message || dar.error || ('执行失败：' + dact)) };
        }
        var dmsg = dar.message || dar.reply || dar.hint;
        if (dmsg) return String(dmsg);
        return '已执行：' + (map.title || dact);
      } catch (e) {
        return { ok: false, reply: '动作执行失败：' + (e && e.message ? e.message : e) };
      }
    }
    if (custom === 'settingsSet') {
      var sk = String(params.key || '').trim();
      var sv = (params.value === undefined || params.value === null) ? '' : String(params.value);
      if (!sk) return { ok: false, reply: '缺少设置项名称 key。' };
      if (/(key|token|secret)$/i.test(sk) && !sv) return { ok: false, reply: '敏感设置项（' + sk + '）必须提供非空值。' };
      var setRes = '';
      try {
        var sb = (typeof bridge !== 'undefined' && bridge && typeof bridge.call === 'function') ? bridge : null;
        if (!sb) { try { if (typeof window !== 'undefined' && window.bridge) sb = window.bridge; } catch (e1) {} }
        if (sb) setRes = await sb.call('setkey', sk, sv);
      } catch (e2) { setRes = ''; }
      if (String(setRes == null ? '' : setRes).trim() === 'ok') {
        return '已更新设置项 ' + sk + (/(key|token|secret)/i.test(sk) ? '（敏感值已写入，不回显）' : (' = ' + sv)) + '。';
      }
      /* 兜底：直接走后端设置接口（同样受管理员与登录态校验） */
      try {
        var ar = await env.callAction('app.setting', { key: sk, value: sv }, 12000);
        if (ar && ar.ok !== false) return '已更新设置项 ' + sk + (/(key|token|secret)/i.test(sk) ? '（敏感值已写入，不回显）' : (' = ' + sv)) + '。';
        return { ok: false, reply: '设置更新失败：' + ((ar && (ar.message || ar.error)) || '后端未返回成功') };
      } catch (e3) {
        return { ok: false, reply: '设置更新失败：' + (String(setRes || '').trim() || (e3 && e3.message ? e3.message : '后端不可达')) };
      }
    }
    return { ok: false, reply: '未实现的后端指令映射：' + (map && map.custom ? map.custom : '') };
  }

  function createBus(opts) {
    opts = opts || {};
    var storage = pickStorage(opts.storage);
    var perm = opts.perm || createPerm({ storage: storage });
    var registry = [];
    var byId = Object.create(null);
    var orderSeq = 0;
    var pending = null;
    var recentKey = opts.recentKey || 'xz_cmd_recent_v1';
    var ROUTE_THRESHOLD = opts.threshold || 80;
    var PENDING_TTL = opts.pendingTtl || 60000;
    var RD = opts.resolveDeps || {};
    var deps = {
      callAction: (typeof RD.callAction === 'function') ? RD.callAction : defaultCallAction,
      isLogged: (typeof RD.isLogged === 'function') ? RD.isLogged : defaultIsLogged,
      collectContext: (typeof RD.collectContext === 'function') ? RD.collectContext : defaultCollectContext,
      runCustom: (typeof RD.runCustom === 'function') ? RD.runCustom : null,
      resolveTimeoutMs: RD.resolveTimeoutMs || 10000,
      capsTimeoutMs: RD.capsTimeoutMs || 8000,
      actionTimeoutMs: RD.actionTimeoutMs || 15000
    };

    function buildCandidates(cmd) {
      var list = [];
      function add(s, weight) {
        var c = canonText(s);
        if (!c) return;
        for (var i = 0; i < list.length; i++) if (list[i].c === c) return;
        list.push({ c: c, w: weight });
      }
      add(cmd.title, 2);
      cmd.aliases.forEach(function (a) { add(a, 1); });
      cmd.keywords.forEach(function (k) { add(k, 0.5); });
      add(String(cmd.id).replace(/\./g, ''), 0.3);
      return list;
    }

    function register(def) {
      if (!def || !def.id) throw new Error('register: id is required');
      var id = String(def.id);
      var existing = byId[id];
      var cmd = {
        id: id,
        title: String(def.title || id),
        group: String(def.group || '其他'),
        aliases: Array.isArray(def.aliases) ? def.aliases.slice() : [],
        keywords: Array.isArray(def.keywords) ? def.keywords.slice() : [],
        example: def.example || '',
        perm: def.perm || 'operate',
        confirmText: def.confirmText || '',
        permToggle: !!def.permToggle,
        hidden: !!def.hidden,
        run: (typeof def.run === 'function') ? def.run : function () { return '未实现'; },
        _order: existing ? existing._order : (orderSeq++)
      };
      cmd._cands = buildCandidates(cmd);
      if (existing) {
        var idx = registry.indexOf(existing);
        if (idx >= 0) registry[idx] = cmd;
      } else {
        registry.push(cmd);
      }
      byId[id] = cmd;
      return cmd;
    }

    function search(query) {
      var raw = String(query == null ? '' : query).trim();
      if (!raw) return [];
      var q = canonQuery(raw);
      if (!q) return [];
      var res = [];
      for (var i = 0; i < registry.length; i++) {
        var cmd = registry[i];
        if (cmd.hidden) continue;
        var best = 0;
        for (var j = 0; j < cmd._cands.length; j++) {
          var cd = cmd._cands[j];
          var s = scorePair(q, cd.c) + (cd.w ? Math.min(1.5, cd.w * 0.5) : 0);
          if (s > best) best = s;
        }
        if (best > 0) {
          res.push({
            id: cmd.id, title: cmd.title, group: cmd.group, perm: cmd.perm,
            score: Math.min(100, Math.round(best * 10) / 10), cmd: cmd
          });
        }
      }
      res.sort(function (a, b) {
        if (b.score !== a.score) return b.score - a.score;
        return a.cmd._order - b.cmd._order;
      });
      return res;
    }

    function match(text) {
      var raw = String(text == null ? '' : text).trim();
      if (!raw) return null;
      if (isAIQuery(raw)) return null;
      var list = search(raw);
      if (!list.length) return null;
      var top = list[0];
      if (top.score < ROUTE_THRESHOLD) return null;
      return { commandId: top.id, title: top.title, group: top.group, score: top.score, cmd: top.cmd };
    }

    function readRecent() {
      try {
        var raw = storage.getItem(recentKey);
        var arr = raw ? JSON.parse(raw) : [];
        if (!Array.isArray(arr)) return [];
        return arr.filter(function (x) { return typeof x === 'string'; }).slice(0, 5);
      } catch (e) { return []; }
    }
    function writeRecent(ids) {
      try { storage.setItem(recentKey, JSON.stringify(ids.slice(0, 5))); } catch (e) {}
    }
    function recordRecent(id) {
      if (!id) return;
      var arr = readRecent().filter(function (x) { return x !== id; });
      arr.unshift(id);
      writeRecent(arr.slice(0, 5));
    }

    var bus = {
      version: VERSION,
      threshold: ROUTE_THRESHOLD,
      lastReply: '',
      _perm: perm,
      register: register,
      get: function (id) { return byId[id] || null; },
      list: function () { return registry.slice(); },
      search: search,
      match: match,
      getRecent: readRecent,
      recordRecent: recordRecent,
      getPending: function () {
        if (!pending) return null;
        if (pending.type === 'group') {
          return {
            type: 'group',
            cmdId: (pending.steps && pending.steps[0]) ? pending.steps[0].commandId : '',
            source: pending.source, title: pending.title, at: pending.at,
            steps: (pending.steps || []).map(function (s) {
              return { commandId: s.commandId, title: s.title, params: s.params, risk: s.risk, requiresConfirm: !!s.requiresConfirm };
            })
          };
        }
        return { type: pending.type || 'cmd', cmdId: pending.cmdId, source: pending.source, title: pending.title, at: pending.at };
      },
      clearPending: function () { pending = null; }
    };

    async function execCore(cmdOrId, ctx) {
      ctx = ctx || {};
      var cmd = (typeof cmdOrId === 'string') ? byId[cmdOrId] : cmdOrId;
      if (!cmd) return { ok: false, executed: false, reply: '未找到指令：' + cmdOrId };
      var source = ctx.source || 'text';
      var chk = perm.check(source, cmd);
      if (!chk.ok) {
        bus.lastReply = chk.reason;
        return { ok: false, executed: false, denied: true, commandId: cmd.id, reply: chk.reason, needPerm: chk };
      }
      if (cmd.confirmText && !ctx.confirmed) {
        pending = { type: 'cmd', cmdId: cmd.id, source: source, at: Date.now(), title: cmd.title };
        var ask = '「' + cmd.title + '」' + cmd.confirmText + '。请再说一次“确认”执行，或说“取消”。';
        bus.lastReply = ask;
        return { ok: true, commandId: cmd.id, needConfirm: true, executed: false, reply: ask };
      }
      try {
        var r = await cmd.run(Object.assign({}, ctx, { source: source, cmdId: cmd.id, perm: perm }));
        var reply = '', ok = true, extra = {};
        if (typeof r === 'string') reply = r;
        else if (r && typeof r === 'object') {
          reply = r.reply || '';
          if (r.ok === false) ok = false;
          extra = r;
        }
        if (!reply) reply = (ok ? '已执行：' : '未执行：') + cmd.title;
        if (pending && (ctx.confirmed || pending.cmdId === cmd.id)) pending = null;
        else if (pending && pending.cmdId !== cmd.id) pending = null;
        if (ok) recordRecent(cmd.id);
        bus.lastReply = reply;
        return Object.assign({ ok: ok, commandId: cmd.id, executed: ok, reply: reply }, extra, { reply: reply, ok: ok });
      } catch (e) {
        var msg = '执行失败：' + (e && e.message ? e.message : e);
        bus.lastReply = msg;
        return { ok: false, executed: false, commandId: cmd.id, reply: msg };
      }
    }
    bus.exec = function (cmdOrId, ctx) {
      return Promise.resolve().then(function () { return execCore(cmdOrId, ctx); });
    };

    function callActionViaDeps(name, args, timeoutMs) {
      return withTimeout(deps.callAction(name, args && typeof args === 'object' ? args : {}), timeoutMs || deps.actionTimeoutMs)
        .then(parseBridgeJson);
    }
    function normalizeRunResult(r) {
      if (typeof r === 'string') return { ok: true, executed: true, denied: false, reply: r };
      if (r && typeof r === 'object') {
        var ok = r.ok !== false;
        return { ok: ok, executed: (r.executed === false) ? false : ok, denied: !!r.denied, reply: r.reply || '' };
      }
      return { ok: true, executed: true, denied: false, reply: '' };
    }
    function stepPermObj(step) {
      var map = step.map || {};
      if (map.cmdId && byId[map.cmdId]) return byId[map.cmdId];
      if (map.permCmdId && byId[map.permCmdId]) return byId[map.permCmdId];
      return { id: step.backendId, title: step.title, perm: map.perm || 'operate', permToggle: !!map.permToggle };
    }
    async function execMappedStep(step, ctx) {
      var map = step.map || {};
      if (step.error) return { ok: false, executed: false, denied: false, reply: step.error };
      if (map.cmdId) {
        var cmd = byId[map.cmdId];
        if (!cmd) return { ok: false, executed: false, denied: false, reply: '前端未注册指令：' + map.cmdId };
        var res = await execCore(cmd, {
          source: (ctx && ctx.source) || 'text',
          rawText: ctx && ctx.rawText,
          params: step.params,
          confirmed: true,
          fromResolve: true
        });
        return { ok: !!res.ok, executed: !!res.executed, denied: !!res.denied, reply: res.reply || '' };
      }
      if (map.custom) {
        var env = {
          bus: bus, perm: perm, root: root,
          callAction: function (name, args, ms) { return callActionViaDeps(name, args, ms); }
        };
        try {
          var rr = deps.runCustom
            ? await deps.runCustom(map, step, ctx || {}, env)
            : await defaultRunCustom(map, step, ctx || {}, env);
          return normalizeRunResult(rr);
        } catch (e) {
          return { ok: false, executed: false, denied: false, reply: '执行失败：' + (e && e.message ? e.message : e) };
        }
      }
      return { ok: false, executed: false, denied: false, reply: '未实现的指令映射：' + step.backendId };
    }
    async function executePreparedSteps(steps, ctx) {
      var results = [];
      var source = (ctx && ctx.source) || 'text';
      var executedAny = false, denied = false;
      for (var i = 0; i < steps.length; i++) {
        var step = steps[i];
        if (step.error) {
          results.push({ backendId: step.backendId, commandId: step.commandId, title: step.title, params: step.params, ok: false, executed: false, denied: false, reply: step.error });
          continue;
        }
        var pchk = perm.check(source, stepPermObj(step));
        if (!pchk.ok) {
          denied = true;
          results.push({ backendId: step.backendId, commandId: step.commandId, title: step.title, params: step.params, ok: false, executed: false, denied: true, reply: pchk.reason });
          break;
        }
        var r = await execMappedStep(step, ctx || {});
        results.push({
          backendId: step.backendId, commandId: step.commandId, title: step.title, params: step.params,
          risk: step.risk, ok: !!r.ok, executed: !!r.executed, denied: !!r.denied, reply: r.reply || ''
        });
        if (r.executed) executedAny = true;
        if (r.denied) { denied = true; break; }
      }
      return { executed: executedAny, denied: denied, results: results };
    }
    function prepareBackendSteps(rawSteps, source, ctx) {
      ctx = ctx || {};
      var context = (ctx.context && typeof ctx.context === 'object') ? ctx.context : {};
      var out = [], denied = null, errText = null;
      var list = Array.isArray(rawSteps) ? rawSteps : [];
      if (!list.length) return { steps: [], error: '解析结果没有可执行指令。', denied: null, commandIds: [] };
      for (var i = 0; i < list.length; i++) {
        var rs = (list[i] && typeof list[i] === 'object') ? list[i] : {};
        var bid = String(rs.commandId || rs.command_id || rs.id || '');
        if (!bid) { errText = '解析结果包含缺少 commandId 的指令。'; break; }
        var pv = validateBackendParams(bid, rs.params || {});
        if (!pv.ok) { errText = '指令「' + bid + '」参数无效：' + pv.errors.join('；'); break; }
        var params = pv.value;
        var map = describeBackendCommand(bid, params);
        if (!map.ok) { errText = map.error || ('未知指令：' + bid); break; }
        var localCmd = map.cmdId ? byId[map.cmdId] : null;
        var permCmd = localCmd || (map.permCmdId && byId[map.permCmdId]) || null;
        var pseudoPerm = { id: bid, title: map.title || bid, perm: map.perm || 'operate', permToggle: !!map.permToggle };
        var needsCase = (map.custom === 'caseExport' || map.custom === 'caseReview' || map.custom === 'kgOpen');
        var stepCaseId = '';
        if (needsCase) {
          stepCaseId = caseIdFromParamsAndContext(params, context);
          if (!stepCaseId) {
            errText = '「' + (map.title || bid) + '」需要案件上下文：请先打开案件详情或选中案件后再试。';
            break;
          }
          params = Object.assign({}, params, { case_id: stepCaseId });
        }
        if (map.custom === 'scanMerge' && !params.session_id) {
          stepCaseId = caseIdFromParamsAndContext(params, context);
          if (!stepCaseId) {
            errText = '「融合现场扫描片段」需要 session_id，或先打开案件详情以便定位扫描会话。';
            break;
          }
        }
        var chk = perm.check(source, permCmd || pseudoPerm);
        if (!chk.ok) {
          denied = { commandId: bid, title: map.title || (localCmd && localCmd.title) || bid, reason: chk.reason, needPerm: chk };
          break;
        }
        var requiresConfirm = !!(rs.requiresConfirm || rs.risk === 'write' || rs.risk === 'destructive' || map.requiresConfirm);
        out.push({
          backendId: bid, commandId: bid, params: params,
          risk: rs.risk || map.risk || 'read',
          requiresConfirm: requiresConfirm,
          confidence: rs.confidence,
          reason: rs.reason || '',
          title: map.title || (localCmd && localCmd.title) || bid,
          caseId: stepCaseId || '',
          map: map
        });
      }
      var ids = out.map(function (s) { return s.commandId; });
      return { steps: out, error: errText, denied: denied, commandIds: ids };
    }
    function formatStepLine(step) {
      var p = (step.params && typeof step.params === 'object') ? step.params : {};
      var line = '· ' + (step.title || step.commandId) + '（' + step.commandId + '） 参数：' + JSON.stringify(p);
      if (step.reason) line += ' · 理由：' + step.reason;
      if (step.confidence !== undefined && step.confidence !== null && step.confidence !== '') line += ' · 置信度 ' + step.confidence;
      return line;
    }
    function buildGroupConfirmReply(resp, steps, mode) {
      var lines = ['以下操作需要确认：'];
      for (var i = 0; i < steps.length; i++) lines.push(formatStepLine(steps[i]));
      var body = lines.join('\n') + '\n请回复“确认”执行，或“取消”。';
      var pre = resp && resp.reply ? String(resp.reply).trim() : '';
      if (mode === 'fallback' && pre && pre.indexOf('离线规则模式') < 0) pre = '离线规则模式：' + pre;
      return (pre ? pre + '\n' : '') + body;
    }
    function composeExecReply(resp, steps, execRes, mode) {
      var lines = [];
      for (var i = 0; i < execRes.results.length; i++) {
        var r = execRes.results[i];
        lines.push('· ' + (r.title || r.commandId) + '：' + (r.reply || (r.ok ? '已执行' : '未执行')));
      }
      var pre = resp && resp.reply ? String(resp.reply).trim() : '';
      if (!pre) pre = execRes.denied ? '执行已中止（权限不足）：' : '已执行解析出的指令：';
      if (mode === 'fallback' && pre.indexOf('离线规则模式') < 0) pre = '离线规则模式：' + pre;
      return pre + '\n' + lines.join('\n');
    }

    async function handlePending(raw, source) {
      if (!pending) return null;
      if (Date.now() - pending.at > PENDING_TTL) { pending = null; return null; }
      var n = normText(raw);
      if (CONFIRM_RE.test(n)) {
        var p = pending;
        pending = null;
        if (p.type === 'group') {
          var gr = await executePreparedSteps(p.steps || [], { source: source || p.source, confirmed: true, fromConfirm: true });
          var lines = [];
          for (var i = 0; i < gr.results.length; i++) {
            var rr = gr.results[i];
            lines.push('· ' + (rr.title || rr.commandId) + '：' + (rr.reply || (rr.ok ? '已执行' : '未执行')));
          }
          var pre = p.backendReply ? String(p.backendReply).trim() + '\n' : '';
          var head = gr.denied ? '确认后执行中止（权限不足）：\n' : '已确认执行：\n';
          var reply = pre + head + lines.join('\n');
          bus.lastReply = reply;
          return {
            handled: true,
            commandId: (p.steps && p.steps[0]) ? p.steps[0].commandId : '',
            reply: reply, executed: !!gr.executed, denied: !!gr.denied, needConfirm: false,
            group: true, mode: p.mode || 'llm',
            commandIds: (p.steps || []).map(function (s) { return s.commandId; })
          };
        }
        var cmd = byId[p.cmdId];
        if (!cmd) return { handled: true, commandId: p.cmdId, executed: false, reply: '待确认指令已失效。' };
        var res = await execCore(cmd, { source: source || p.source, confirmed: true, fromConfirm: true });
        return {
          handled: true, commandId: cmd.id, reply: res.reply,
          executed: !!res.executed, denied: !!res.denied, needConfirm: false
        };
      }
      if (CANCEL_RE.test(n)) {
        var pc = pending;
        pending = null;
        var ctitle = pc.title || (pc.type === 'group' && pc.steps && pc.steps[0] ? pc.steps[0].title : '') || '操作';
        return { handled: true, commandId: pc.cmdId || (pc.steps && pc.steps[0] ? pc.steps[0].commandId : ''), executed: false, reply: '已取消：' + ctitle + '。' };
      }
      // 其他文本：丢弃过期/待确认状态，再按新指令正常路由
      pending = null;
      return null;
    }

    /* ---- 通用界面控件语义兜底：结构化指令/后端意图未命中时，按当前可见控件文字匹配并点击（覆盖设置项与任意按钮） ---- */
    function domControlFallback(raw, source) {
      if (!IS_BROWSER || typeof document === 'undefined') return null;
      var q = canonQuery(raw);
      if (!q || q.length < 2) return null;
      try {
        if (perm && typeof perm.get === 'function') {
          if (!perm.get(source || 'text', 'settings') && !perm.get(source || 'text', 'navigate')) return null;
        }
      } catch (e0) {}
      var nodes = document.querySelectorAll('button,[role="button"],input[type="checkbox"],input[type="radio"],label,summary,select');
      var best = null, bestScore = 0;
      for (var i = 0; i < nodes.length && i < 4000; i++) {
        var el = nodes[i];
        try { if (el.disabled) continue; } catch (e1) {}
        var r = null;
        try { r = el.getBoundingClientRect(); } catch (e2) {}
        if (!r || r.width < 4 || r.height < 4) continue;
        if (r.bottom < 0 || r.top > ((window.innerHeight || 1000) + 40)) continue;
        var text = '';
        try {
          text = String(el.getAttribute('aria-label') || el.getAttribute('title') || (el.tagName === 'INPUT' ? (el.labels && el.labels[0] ? el.labels[0].innerText : '') : el.innerText) || '').trim();
        } catch (e3) { text = ''; }
        if (!text || text.length > 48) continue;
        var t = canonQuery(text);
        if (!t) continue;
        var sc = 0;
        if (t === q) sc = 1;
        else if (q.indexOf(t) >= 0 && t.length >= 2) sc = 0.72 + Math.min(0.2, (t.length / q.length) * 0.2);
        else if (t.indexOf(q) >= 0 && q.length >= 2) sc = 0.7 + Math.min(0.2, (q.length / t.length) * 0.2);
        if (sc > bestScore) { bestScore = sc; best = el; }
      }
      if (!best || bestScore < 0.72) return null;
      var label = '';
      try { label = String(best.getAttribute('aria-label') || best.getAttribute('title') || best.innerText || '').trim().slice(0, 30); } catch (e4) {}
      try { best.click(); } catch (e5) { return null; }
      var after = '';
      try { if (best.type === 'checkbox' || best.type === 'radio') after = best.checked ? '（已开启）' : '（已关闭）'; } catch (e6) {}
      return { handled: true, executed: true, via: 'dom-control', reply: '已为你操作界面控件「' + (label || '目标控件') + '」' + after + '。' };
    }

    async function localFallback(raw, source, why) {
      var res = null;
      try { res = await bus.route(raw, source); } catch (e) { res = null; }
      if (res && res.handled) {
        res.offline = true;
        res.mode = res.mode || 'fallback';
        res.via = 'local';
        res.fallbackReason = why || '';
        res.reply = '【离线规则模式】' + (res.reply || '');
        return res;
      }
      var dom = domControlFallback(raw, source);
      if (dom) { dom.offline = true; dom.mode = 'fallback'; dom.fallbackReason = why || ''; return dom; }
      return { handled: false, offline: true, mode: 'fallback', via: 'local', fallbackReason: why || '', reply: '' };
    }

    bus.route = async function (text, source) {
      source = source || 'text';
      var raw = String(text == null ? '' : text).trim();
      if (!raw) return { handled: false };
      var pend = await handlePending(raw, source);
      if (pend) return pend;
      var m = match(raw);
      if (!m) return { handled: false };
      var res = await bus.exec(m.cmd, { source: source, rawText: raw, fromRoute: true });
      return {
        handled: true,
        commandId: m.cmd.id,
        reply: res.reply,
        needConfirm: !!res.needConfirm,
        executed: !!res.executed,
        denied: !!res.denied
      };
    };

    /* 语义解析主入口：后端 intent.resolve 主判定 + 本地 XZCmd 离线兜底
     * 返回 { handled, reply, executed, needConfirm, denied, mode, offline, ... } */
    bus.resolve = async function (text, source) {
      source = source || 'text';
      var raw = String(text == null ? '' : text).trim();
      if (!raw) return { handled: false };
      var pend = await handlePending(raw, source);
      if (pend) return pend;
      if (!deps.isLogged()) {
        return await localFallback(raw, source, '未登录');
      }
      var ctx = {};
      try { ctx = deps.collectContext() || {}; } catch (e) { ctx = {}; }
      var reqArgs = { text: raw, source: source, context: ctx };
      if (ctx && ctx.session_id) reqArgs.session_id = String(ctx.session_id);
      try { if (perm && typeof perm.describe === 'function') reqArgs.current_permissions = perm.describe(); } catch (e) {}
      var resp = null, err = null;
      try {
        var rawResp = await withTimeout(deps.callAction('intent.resolve', reqArgs), deps.resolveTimeoutMs);
        resp = parseBridgeJson(rawResp);
        if (!resp) throw new Error('后端返回不是有效 JSON');
      } catch (e) { err = e; resp = null; }
      if (!resp || resp.ok === false) {
        var why = resp && (resp.message || resp.error) ? (resp.message || resp.error) : (err && err.message ? err.message : '语义解析失败');
        var fb = await localFallback(raw, source, why);
        if (resp && resp.request_id && fb) fb.request_id = resp.request_id;
        return fb;
      }
      var cmds = (Array.isArray(resp.commands) && resp.commands.length) ? resp.commands : (Array.isArray(resp.steps) ? resp.steps : []);
      var mode = resp.mode === 'fallback' ? 'fallback' : 'llm';
      var intent = String(resp.intent || '');
      if ((intent === 'chat' || intent === 'query' || !cmds.length) && mode === 'fallback') {
        var lr = null;
        try { lr = await bus.route(raw, source); } catch (e) { lr = null; }
        if (lr && lr.handled) {
          lr.offline = true; lr.mode = 'fallback'; lr.via = 'local-fallback';
          lr.reply = '【离线规则模式】' + (lr.reply || '');
          return lr;
        }
        var dom1 = domControlFallback(raw, source);
        if (dom1) { dom1.offline = true; dom1.mode = 'fallback'; dom1.intent = intent || 'chat'; dom1.request_id = resp.request_id || ''; return dom1; }
        return { handled: false, offline: true, mode: 'fallback', intent: intent || 'chat', reply: resp.reply || '', request_id: resp.request_id || '' };
      }
      if (intent === 'chat' || intent === 'query' || !cmds.length) {
        /* 在线大模型判定为对话/查询/未选命令：尊重语义结果，不用本地固定词别名抢跑。
         * 仅对当前可见界面控件做一次“控件语义兜底”（点击匹配的可见控件），保证任意按钮/设置项可达。 */
        var dom2 = domControlFallback(raw, source);
        if (dom2) { dom2.mode = mode; dom2.offline = false; dom2.runIntent = intent || 'chat'; dom2.request_id = resp.request_id || ''; return dom2; }
        return { handled: false, mode: mode, intent: intent || 'chat', reply: resp.reply || '', request_id: resp.request_id || '', offline: false };
      }
      var prep = prepareBackendSteps(cmds, source, { context: ctx });
      if (prep.error) {
        var er = prep.error;
        if (mode === 'fallback' && resp.reply) er = String(resp.reply) + '\n' + er;
        return { handled: true, executed: false, denied: false, needConfirm: false, mode: mode, offline: mode === 'fallback', reply: er, commandIds: prep.commandIds || [], request_id: resp.request_id || '', confidence: resp.confidence };
      }
      if (prep.denied) {
        bus.lastReply = prep.denied.reason;
        return {
          handled: true, executed: false, denied: true, needConfirm: false, mode: mode, offline: mode === 'fallback',
          reply: prep.denied.reason + '（已中止执行）', needPerm: prep.denied.needPerm,
          commandIds: prep.commandIds, request_id: resp.request_id || '', confidence: resp.confidence
        };
      }
      var anyConfirm = prep.steps.some(function (s) { return !!s.requiresConfirm; });
      if (anyConfirm) {
        pending = {
          type: 'group', steps: prep.steps, source: source, at: Date.now(),
          title: prep.steps[0] ? prep.steps[0].title : '批量操作',
          backendReply: resp.reply || '', mode: mode
        };
        var ask = buildGroupConfirmReply(resp, prep.steps, mode);
        bus.lastReply = ask;
        return {
          handled: true, executed: false, needConfirm: true, denied: false, mode: mode, offline: mode === 'fallback',
          reply: ask, commandIds: prep.commandIds, request_id: resp.request_id || '', confidence: resp.confidence
        };
      }
      var execRes = await executePreparedSteps(prep.steps, { source: source, rawText: raw, context: ctx, confirmed: true, fromResolve: true });
      var reply = composeExecReply(resp, prep.steps, execRes, mode);
      bus.lastReply = reply;
      return {
        handled: true, executed: !!execRes.executed, denied: !!execRes.denied, needConfirm: false,
        mode: mode, offline: mode === 'fallback', reply: reply,
        commandId: prep.steps.length === 1 ? prep.steps[0].commandId : (prep.commandIds[0] || ''),
        commandIds: prep.commandIds, results: execRes.results,
        request_id: resp.request_id || '', confidence: resp.confidence, backend: resp, intent: intent
      };
    };

    /* 命令面板点击远端能力的执行入口（与 resolve 共用映射/权限/确认/执行器） */
    bus.executeRemote = async function (backendId, params, ctx) {
      ctx = ctx || {};
      var source = ctx.source || 'text';
      var meta = ctx.remoteMeta || getRemoteCapMeta(backendId);
      var context = ctx.context || deps.collectContext() || {};
      var rawStep = {
        commandId: backendId, params: params || {},
        risk: meta && meta.risk, requiresConfirm: !!(meta && meta.requiresConfirm)
      };
      var prep = prepareBackendSteps([rawStep], source, { context: context });
      if (prep.error) return { ok: false, handled: true, executed: false, denied: false, needConfirm: false, reply: prep.error, commandId: backendId };
      if (prep.denied) {
        bus.lastReply = prep.denied.reason;
        return { ok: false, handled: true, executed: false, denied: true, needConfirm: false, reply: prep.denied.reason, commandId: backendId };
      }
      var step = prep.steps[0];
      if (step.requiresConfirm && !ctx.confirmed) {
        pending = { type: 'group', steps: prep.steps, source: source, at: Date.now(), title: step.title, backendReply: '', mode: 'palette' };
        var ask = '以下操作需要确认：\n' + formatStepLine(step) + '\n请回复“确认”执行，或“取消”。';
        bus.lastReply = ask;
        return { ok: true, handled: true, executed: false, needConfirm: true, reply: ask, commandId: backendId };
      }
      var execRes = await executePreparedSteps(prep.steps, { source: source, rawText: ctx.rawText || '', context: context, confirmed: true, fromPalette: !!ctx.fromPalette });
      var rr = execRes.results[0] || { ok: false, reply: '未执行' };
      var reply = rr.reply || (rr.ok ? '已执行' : '未执行');
      bus.lastReply = reply;
      return { ok: !!rr.ok, handled: true, executed: !!rr.executed, denied: !!rr.denied, needConfirm: false, reply: reply, commandId: backendId, params: step.params };
    };

    bus.refreshCapabilities = function () {
      return withTimeout(deps.callAction('intent.capabilities', {}), deps.capsTimeoutMs).then(function (raw) {
        var r = parseBridgeJson(raw);
        if (!r || r.ok === false || !Array.isArray(r.commands)) return null;
        capsState.loaded = true;
        capsState.remote = true;
        capsState.version = String(r.version || '');
        capsState.categories = Array.isArray(r.categories) ? r.categories : [];
        capsState.commands = r.commands.filter(function (c) { return c && typeof c === 'object' && c.id; });
        saveCapsCache();
        try { if (IS_BROWSER && paletteOpen && paletteInput) renderPalette(paletteInput.value); } catch (e) {}
        return { version: capsState.version, categories: capsState.categories, commands: capsState.commands };
      }).catch(function () { return null; });
    };
    bus.getCapabilities = function () {
      return {
        loaded: !!capsState.loaded, remote: !!capsState.remote, version: capsState.version || '',
        categories: (capsState.categories || []).slice(), commands: (capsState.commands || []).slice()
      };
    };

    return bus;
  }

  /* ---------------- 远端能力目录缓存（intent.capabilities） ---------------- */
  var CAPS_CACHE_KEY = 'xz_intent_caps_cache_v1';
  var CAPS_CACHE_VERSION = 2;
  var capsState = { loaded: false, remote: false, version: '', categories: [], commands: [] };
  function getRemoteCapMeta(backendId) {
    var list = capsState.commands || [];
    for (var i = 0; i < list.length; i++) {
      if (list[i] && list[i].id === backendId) return list[i];
    }
    return null;
  }
  function saveCapsCache() {
    try {
      if (!IS_BROWSER || !root.localStorage) return;
      root.localStorage.setItem(CAPS_CACHE_KEY, JSON.stringify({
        schema: CAPS_CACHE_VERSION,
        version: capsState.version || '',
        categories: capsState.categories || [],
        commands: capsState.commands || [],
        savedAt: Date.now()
      }));
    } catch (e) {}
  }
  function loadCapsCache() {
    if (!IS_BROWSER) return;
    try {
      var raw = root.localStorage ? root.localStorage.getItem(CAPS_CACHE_KEY) : null;
      if (!raw) return;
      var c = JSON.parse(raw);
      if (!c || c.schema !== CAPS_CACHE_VERSION || !Array.isArray(c.commands)) return;
      capsState.loaded = true;
      capsState.remote = true;
      capsState.version = String(c.version || '');
      capsState.categories = Array.isArray(c.categories) ? c.categories : [];
      capsState.commands = c.commands.filter(function (x) { return x && typeof x === 'object' && x.id; });
    } catch (e) {}
  }

  /* ---------------- 浏览器侧 DOM 辅助 ---------------- */
  function byId(id) { return (typeof document !== 'undefined') ? document.getElementById(id) : null; }
  function clickId(id) { var el = byId(id); if (!el) return false; try { el.click(); return true; } catch (e) { return false; } }
  function isVActive() { try { return typeof vActive !== 'undefined' && !!vActive; } catch (e) { return false; } }
  function isCActive() { try { return typeof cActive !== 'undefined' && !!cActive; } catch (e) { return false; } }
  function isLogged() { try { return !(typeof loggedIn !== 'undefined' && loggedIn === false); } catch (e) { return true; } }
  function sceneApi() { return (typeof window !== 'undefined' && window.__XZScene3D) ? window.__XZScene3D : null; }
  function sceneOpenNow() { var l = byId('scene3dLayer'); return !!(l && l.classList.contains('show')); }
  function ensureScene() {
    var api = sceneApi();
    if (!api) return null;
    if (!sceneOpenNow()) { try { api.open(); } catch (e) {} }
    return api;
  }
  function navTo(label) {
    if (typeof xzNavMod === 'function') { try { if (xzNavMod(label)) return true; } catch (e) {} }
    if (typeof document === 'undefined') return false;
    var btns = document.querySelectorAll('.rail-btn');
    for (var i = 0; i < btns.length; i++) {
      if (btns[i].getAttribute('data-mod') === label) { try { btns[i].click(); return true; } catch (e) {} }
    }
    return false;
  }
  function delay(ms) { return new Promise(function (r) { setTimeout(r, ms); }); }

  /* ---------------- 设置面板：分组展开 / 搜索 / 权限 UI ---------------- */
  function whenSettingsShown(cb, maxTries) {
    var tries = 0;
    var limit = maxTries || 40;
    (function poll() {
      var l = byId('settingsLayer');
      if (l && l.classList.contains('show')) { cb(); return; }
      if (++tries > limit) return;
      setTimeout(poll, 50);
    })();
  }
  function openSettingsGroup(groupId) {
    if (typeof document === 'undefined') return;
    var layer = byId('settingsLayer');
    function focus() {
      var l = byId('settingsLayer');
      if (!l || !l.classList.contains('show')) return;
      var search = byId('setSearch');
      if (search && search.value) { search.value = ''; applySettingsFilter(''); }
      var g = byId(groupId);
      if (g) {
        if (g.tagName === 'DETAILS') g.open = true;
        try { if (g.scrollIntoView) g.scrollIntoView({ block: 'start', behavior: 'smooth' }); } catch (e) { try { g.scrollIntoView(); } catch (e2) {} }
      }
      syncPermUI();
    }
    if (layer && layer.classList.contains('show')) { focus(); return; }
    var btn = byId('btnSettings');
    if (btn) btn.click();
    else if (typeof openSettings === 'function') { try { openSettings(); } catch (e) {} }
    whenSettingsShown(focus);
  }

  function applySettingsFilter(q) {
    if (typeof document === 'undefined') return;
    var layer = byId('settingsLayer');
    if (!layer) return;
    var nq = normText(q);
    var groups = layer.querySelectorAll('details.set-group');
    var emptyEl = byId('setSearchEmpty');
    if (!nq) {
      var allItems = layer.querySelectorAll('[data-set-item]');
      for (var i = 0; i < allItems.length; i++) allItems[i].style.display = '';
      for (var g = 0; g < groups.length; g++) {
        groups[g].style.display = '';
        var defOpen = groups[g].getAttribute('data-open-default');
        if (defOpen !== null) groups[g].open = (defOpen === '1');
      }
      if (emptyEl) emptyEl.style.display = 'none';
      return;
    }
    var any = false;
    for (var gi = 0; gi < groups.length; gi++) {
      var grp = groups[gi];
      var items = grp.querySelectorAll('[data-set-item]');
      var visible = 0;
      for (var j = 0; j < items.length; j++) {
        var it = items[j];
        var hay = normText((it.getAttribute('data-kw') || '') + ' ' + it.textContent);
        var hit = hay.indexOf(nq) >= 0;
        it.style.display = hit ? '' : 'none';
        if (hit) visible++;
      }
      if (visible > 0) { grp.style.display = ''; grp.open = true; any = true; }
      else grp.style.display = 'none';
    }
    if (emptyEl) emptyEl.style.display = any ? 'none' : '';
  }

  function syncPermUI() {
    if (typeof document === 'undefined') return;
    var Perm = (typeof window !== 'undefined' && window.XZPerm) ? window.XZPerm : null;
    if (!Perm) return;
    var masters = document.querySelectorAll('[data-perm-master]');
    for (var i = 0; i < masters.length; i++) {
      var m = masters[i].getAttribute('data-perm-master');
      masters[i].checked = Perm.isMaster(m);
    }
    var boxes = document.querySelectorAll('[data-perm]');
    for (var j = 0; j < boxes.length; j++) {
      var parts = String(boxes[j].getAttribute('data-perm')).split(':');
      boxes[j].checked = Perm.get(parts[0], parts[1]);
    }
  }

  function handlePermChange(ev) {
    if (typeof document === 'undefined') return;
    var srcLabel = SOURCE_LABELS[ev && ev.source] || ev && ev.source || '';
    var msg = '';
    if (ev && ev.action === 'master') {
      msg = (ev.value ? '已开启' : '已关闭') + '「' + srcLabel + '指令」总权限';
    } else if (ev) {
      msg = (ev.value ? '已开启' : '已关闭') + '「' + srcLabel + ' · ' + (SCOPE_LABELS[ev.scope] || ev.scope) + '」权限';
    }
    try { if (typeof toast === 'function' && msg) toast(msg); } catch (e) {}
    try { if (typeof console !== 'undefined' && console.info) console.info('[XZPerm] ' + msg); } catch (e) {}
    try { window.dispatchEvent(new CustomEvent('xz-perm-changed', { detail: ev || {} })); } catch (e) {}
    syncPermUI();
  }

  /* ---------------- 命令面板 ---------------- */
  var paletteEl = null, paletteInput = null, paletteList = null, paletteFormEl = null;
  var paletteOpen = false, paletteItems = [], paletteSel = 0, paletteMode = 'cmd';
  var paletteFormOpen = false, paletteFormEntry = null;
  var XZCmd = null, XZPerm = null;

  function permStatusText(cmd) {
    var chk = XZPerm.check('text', cmd);
    var scopeTxt = cmd.permToggle ? '权限开关' : (cmd.perm === 'scene' ? '场景操作' : (cmd.perm === 'navigate' ? '导航' : (cmd.perm === 'settings' ? '修改设置' : '案件操作')));
    return { ok: chk.ok, text: (chk.ok ? '允许' : '需开启') + ' · ' + scopeTxt };
  }

  function remotePermCheckObj(entry) {
    if (entry.localCmd) return entry.localCmd;
    var map = describeBackendCommand(entry.backendId, {}) || {};
    if (map && map.permToggle) return { id: entry.backendId, title: entry.title, perm: map.perm || 'settings', permToggle: true };
    if (map && map.cmdId && XZCmd.get(map.cmdId)) return XZCmd.get(map.cmdId);
    if (map && map.permCmdId && XZCmd.get(map.permCmdId)) return XZCmd.get(map.permCmdId);
    var scope = (entry.remote && entry.remote.scope) || (map && map.perm) || 'operate';
    return { id: entry.backendId, title: entry.title, perm: scope };
  }

  function requiredParamNames(schema) {
    var names = [];
    Object.keys(schema || {}).forEach(function (n) {
      if (schema[n] && schema[n].required) names.push(n);
    });
    return names;
  }

  /* 合并远端能力目录与本地注册表：同 id 项合并显示；远端候选按中文分组 */
  function buildUnifiedPaletteEntries() {
    var entries = [];
    var remote = (capsState && Array.isArray(capsState.commands)) ? capsState.commands : [];
    var localAll = XZCmd.list();
    var localById = {};
    var remoteById = {};
    for (var i = 0; i < localAll.length; i++) {
      if (!localAll[i].hidden) localById[localAll[i].id] = localAll[i];
    }
    for (var r = 0; r < remote.length; r++) {
      var rc = remote[r];
      if (!rc || !rc.id) continue;
      remoteById[rc.id] = rc;
      var params = (rc.params && typeof rc.params === 'object') ? rc.params : {};
      if (localById[rc.id]) {
        var lc = localById[rc.id];
        entries.push({
          key: 'R:' + rc.id, kind: 'remote', backendId: rc.id, cmdId: lc.id, localCmd: lc,
          title: lc.title || rc.title || rc.id, displayId: lc.id,
          group: lc.group || remoteGroupTitle(rc.group, capsState.categories),
          remote: rc, params: params, risk: rc.risk || 'read', requiresConfirm: !!rc.requiresConfirm
        });
      } else {
        entries.push({
          key: 'R:' + rc.id, kind: 'remote', backendId: rc.id, cmdId: null, localCmd: null,
          title: rc.title || rc.id, displayId: rc.id,
          group: remoteGroupTitle(rc.group, capsState.categories),
          remote: rc, params: params, risk: rc.risk || 'read', requiresConfirm: !!rc.requiresConfirm
        });
      }
    }
    for (var j = 0; j < localAll.length; j++) {
      var c = localAll[j];
      if (c.hidden) continue;
      if (remoteById[c.id]) continue;
      entries.push({
        key: 'L:' + c.id, kind: 'local', cmdId: c.id, localCmd: c, title: c.title, displayId: c.id,
        group: c.group, remote: null, params: {}, risk: null
      });
    }
    return entries;
  }

  function closePaletteForm() {
    paletteFormOpen = false;
    paletteFormEntry = null;
    if (paletteFormEl) {
      paletteFormEl.classList.remove('show');
      paletteFormEl.innerHTML = '';
    }
  }

  function openPaletteParamForm(entry) {
    if (!paletteFormEl) return;
    paletteFormOpen = true;
    paletteFormEntry = entry;
    var schema = entry.params || {};
    paletteFormEl.innerHTML = '';
    var title = document.createElement('div');
    title.className = 'cf-title';
    title.textContent = '执行「' + entry.title + '」— 请填写必填参数（' + entry.backendId + '）';
    paletteFormEl.appendChild(title);
    var fields = [];
    Object.keys(schema).forEach(function (name) {
      var def = schema[name] || {};
      if (!def.required) return;
      var row = document.createElement('div');
      row.className = 'cf-row';
      var lab = document.createElement('label');
      lab.textContent = name + (def.description ? '（' + def.description + '）' : '');
      var ctrl;
      if (Array.isArray(def.enum)) {
        ctrl = document.createElement('select');
        ctrl.dataset.param = name;
        ctrl.dataset.type = def.type || 'string';
        var ph = document.createElement('option');
        ph.value = ''; ph.textContent = '请选择…';
        ctrl.appendChild(ph);
        def.enum.forEach(function (v) {
          var o = document.createElement('option');
          o.value = String(v); o.textContent = String(v);
          if (def.default !== undefined && String(def.default) === String(v)) o.selected = true;
          ctrl.appendChild(o);
        });
      } else if (def.type === 'boolean') {
        ctrl = document.createElement('select');
        ctrl.dataset.param = name;
        ctrl.dataset.type = 'boolean';
        var ph2 = document.createElement('option');
        ph2.value = ''; ph2.textContent = '请选择…';
        ctrl.appendChild(ph2);
        var oTrue = document.createElement('option');
        oTrue.value = 'true'; oTrue.textContent = '开启 / 是 (true)';
        ctrl.appendChild(oTrue);
        var oFalse = document.createElement('option');
        oFalse.value = 'false'; oFalse.textContent = '关闭 / 否 (false)';
        ctrl.appendChild(oFalse);
        if (def.default === true) oTrue.selected = true;
        else if (def.default === false) oFalse.selected = true;
      } else {
        ctrl = document.createElement('input');
        ctrl.type = (def.type === 'number' || def.type === 'integer') ? 'number' : 'text';
        ctrl.dataset.param = name;
        ctrl.dataset.type = def.type || 'string';
        if (def.default !== undefined && def.default !== null) ctrl.value = String(def.default);
        ctrl.placeholder = def.description || name;
      }
      row.appendChild(lab);
      row.appendChild(ctrl);
      paletteFormEl.appendChild(row);
      fields.push(ctrl);
    });
    var err = document.createElement('div');
    err.className = 'cf-err';
    err.id = 'cmdPaletteFormErr';
    paletteFormEl.appendChild(err);
    var actions = document.createElement('div');
    actions.className = 'cf-actions';
    var btnCancel = document.createElement('button');
    btnCancel.className = 'act';
    btnCancel.type = 'button';
    btnCancel.textContent = '取消';
    var btnOk = document.createElement('button');
    btnOk.className = 'act';
    btnOk.type = 'button';
    btnOk.textContent = '执行';
    actions.appendChild(btnCancel);
    actions.appendChild(btnOk);
    paletteFormEl.appendChild(actions);
    btnCancel.onclick = function () {
      closePaletteForm();
      try { paletteInput.focus(); } catch (e) {}
    };
    function submitForm() {
      var values = {};
      fields.forEach(function (ctrl) {
        var name = ctrl.dataset.param;
        var type = ctrl.dataset.type;
        var raw = ctrl.value;
        if (raw === '' || raw === null || raw === undefined) return;
        if (type === 'boolean') values[name] = (raw === 'true');
        else if (type === 'number' || type === 'integer') {
          var n = Number(raw);
          values[name] = (type === 'integer') ? Math.floor(n) : n;
        } else values[name] = raw;
      });
      var pv = validateBackendParams(entry.backendId, values);
      if (!pv.ok) {
        err.textContent = '参数校验失败：' + pv.errors.join('；');
        return;
      }
      var target = entry;
      closePaletteForm();
      closePalette();
      executeRemoteEntry(target.backendId, pv.value, target);
    }
    btnOk.onclick = submitForm;
    paletteFormEl.onkeydown = function (ev) {
      if (ev.key === 'Enter') { ev.preventDefault(); submitForm(); }
    };
    paletteFormEl.classList.add('show');
    try { if (fields[0]) fields[0].focus(); } catch (e) {}
  }

  function buildPalette() {
    if (paletteEl || typeof document === 'undefined') return paletteEl;
    var layer = document.createElement('div');
    layer.className = 'cmdp-layer';
    layer.id = 'cmdPalette';
    layer.innerHTML =
      '<div class="cmdp-card glass" role="dialog" aria-label="命令面板">' +
        '<div class="cmdp-input-row">' +
          '<svg class="ic"><use href="#i-search"></use></svg>' +
          '<input id="cmdPaletteInput" type="text" placeholder="输入指令或关键词（如：打开设置 / 现场3D / 平面图）…" autocomplete="off" spellcheck="false">' +
          '<span class="cmdp-esc">Esc</span>' +
        '</div>' +
        '<div class="cmdp-form" id="cmdPaletteForm"></div>' +
        '<div class="cmdp-list" id="cmdPaletteList"></div>' +
        '<div class="cmdp-foot"><span>↑↓ 选择 · Enter 执行 · 无匹配时 Enter 交给 AI 对话</span><span>语音 / 文字 / 手势 共用同一指令总线</span></div>' +
      '</div>';
    document.body.appendChild(layer);
    paletteEl = layer;
    paletteInput = layer.querySelector('#cmdPaletteInput');
    paletteList = layer.querySelector('#cmdPaletteList');
    paletteFormEl = layer.querySelector('#cmdPaletteForm');
    paletteEl.addEventListener('mousedown', function (e) { if (e.target === paletteEl) closePalette(); });
    paletteList.addEventListener('click', function (e) {
      var t = e.target;
      var it = (t && t.closest) ? t.closest('.cmdp-item') : null;
      if (!it) return;
      var key = it.getAttribute('data-key');
      var id = it.getAttribute('data-id');
      for (var i = 0; i < paletteItems.length; i++) {
        if (paletteItems[i].key === key && paletteItems[i].entry) { executePaletteEntry(paletteItems[i]); return; }
      }
      if (id) executePaletteItem(id);
    });
    paletteInput.addEventListener('input', function () {
      closePaletteForm();
      renderPalette(paletteInput.value);
    });
    paletteInput.addEventListener('keydown', function (e) {
      if (e.key === 'ArrowDown') { e.preventDefault(); movePaletteSel(1); }
      else if (e.key === 'ArrowUp') { e.preventDefault(); movePaletteSel(-1); }
      else if (e.key === 'Enter') {
        if (e.isComposing || e.keyCode === 229) return;
        e.preventDefault();
        if (paletteFormOpen) return;
        if (paletteMode === 'ai') { submitPaletteAI(paletteInput.value.trim()); return; }
        var it = paletteItems[paletteSel];
        if (it) executePaletteEntry(it);
        else if (paletteInput.value.trim()) submitPaletteAI(paletteInput.value.trim());
      }
    });
    return paletteEl;
  }

  function updatePaletteSel() {
    for (var i = 0; i < paletteItems.length; i++) {
      var on = i === paletteSel;
      if (paletteItems[i].el.classList) paletteItems[i].el.classList.toggle('sel', on);
      if (on && paletteItems[i].el.scrollIntoView) {
        try { paletteItems[i].el.scrollIntoView({ block: 'nearest' }); } catch (e) {}
      }
    }
  }
  function movePaletteSel(delta) {
    if (!paletteItems.length) return;
    paletteSel = (paletteSel + delta + paletteItems.length) % paletteItems.length;
    updatePaletteSel();
  }

  function renderPalette(query) {
    if (!paletteList) return;
    paletteList.innerHTML = '';
    paletteItems = [];
    paletteSel = 0;
    var raw = String(query || '').trim();
    var groups = {};
    function pushGroup(g, entry) { if (!groups[g]) groups[g] = []; groups[g].push(entry); }
    var entries = buildUnifiedPaletteEntries();
    if (!raw) {
      paletteMode = 'cmd';
      var recIds = XZCmd.getRecent();
      for (var ri = 0; ri < recIds.length; ri++) {
        var recId = recIds[ri];
        var found = null;
        var recLocal = XZCmd.get(recId);
        for (var ei = 0; ei < entries.length; ei++) {
          if (entries[ei].cmdId === recId || (entries[ei].localCmd && entries[ei].localCmd.id === recId)) { found = entries[ei]; break; }
        }
        if (found) pushGroup('最近使用', found);
        else if (recLocal && !recLocal.hidden) {
          pushGroup('最近使用', { key: 'L:' + recLocal.id, kind: 'local', cmdId: recLocal.id, localCmd: recLocal, title: recLocal.title, displayId: recLocal.id, group: recLocal.group, remote: null, params: {}, risk: null });
        }
      }
      for (var i = 0; i < entries.length; i++) pushGroup(entries[i].group, entries[i]);
    } else {
      var localRes = XZCmd.search(raw);
      var localScore = {};
      for (var ls = 0; ls < localRes.length; ls++) localScore[localRes[ls].id] = localRes[ls].score;
      var results = [];
      for (var k = 0; k < entries.length; k++) {
        var e = entries[k];
        var sc = 0;
        if (e.kind === 'local') {
          sc = localScore[e.cmdId] || 0;
        } else {
          sc = scoreRemoteCapability(raw, e.remote);
          if (e.localCmd && localScore[e.localCmd.id]) sc = Math.max(sc, localScore[e.localCmd.id]);
        }
        if (sc > 0) results.push({ entry: e, score: sc });
      }
      results.sort(function (a, b) { return b.score - a.score; });
      if (!results.length) {
        paletteMode = 'ai';
        var em = document.createElement('div');
        em.className = 'cmdp-empty';
        em.textContent = '没有匹配的指令。按 Enter 把“' + raw + '”交给 AI 对话，或修改关键词。';
        paletteList.appendChild(em);
        return;
      }
      paletteMode = 'cmd';
      for (var q = 0; q < results.length; q++) pushGroup(results[q].entry.group, results[q].entry);
    }
    var order = [];
    for (var oi = 0; oi < GROUP_ORDER.length; oi++) if (groups[GROUP_ORDER[oi]]) order.push(GROUP_ORDER[oi]);
    if (capsState && Array.isArray(capsState.categories)) {
      for (var ci = 0; ci < capsState.categories.length; ci++) {
        var cat = capsState.categories[ci];
        if (!cat || !cat.id) continue;
        var rt = remoteGroupTitle(cat.id, capsState.categories);
        if (groups[rt] && order.indexOf(rt) < 0) order.push(rt);
      }
    }
    Object.keys(groups).forEach(function (g) { if (order.indexOf(g) < 0) order.push(g); });
    order.forEach(function (g) {
      var gt = document.createElement('div');
      gt.className = 'cmdp-group-title';
      var gs = document.createElement('span'); gs.textContent = g;
      var gc = document.createElement('span'); gc.textContent = String(groups[g].length);
      gt.appendChild(gs); gt.appendChild(gc);
      paletteList.appendChild(gt);
      groups[g].forEach(function (entry) {
        var permObj = entry.kind === 'local' ? entry.localCmd : remotePermCheckObj(entry);
        var ps = permStatusText(permObj);
        var el = document.createElement('div');
        el.className = 'cmdp-item';
        el.setAttribute('data-key', entry.key);
        el.setAttribute('data-id', entry.displayId);
        var t1 = document.createElement('span'); t1.className = 'ci-title'; t1.textContent = entry.title;
        var t2 = document.createElement('span'); t2.className = 'ci-cmd'; t2.textContent = entry.displayId;
        el.appendChild(t1); el.appendChild(t2);
        if (entry.kind === 'remote') {
          var rk = entry.risk || 'read';
          var rkText = rk === 'write' ? '写' : (rk === 'destructive' ? '危险' : '读');
          if (entry.requiresConfirm) rkText += '·需确认';
          var tr = document.createElement('span');
          tr.className = 'ci-perm ci-risk ' + (rk === 'read' ? 'ok' : 'need');
          tr.textContent = rkText;
          el.appendChild(tr);
        }
        var t3 = document.createElement('span');
        t3.className = 'ci-perm ' + (ps.ok ? 'ok' : 'need');
        t3.textContent = ps.text;
        el.appendChild(t3);
        paletteList.appendChild(el);
        paletteItems.push({ key: entry.key, id: entry.displayId, el: el, entry: entry });
      });
    });
    updatePaletteSel();
  }

  function openPalette() {
    if (typeof document === 'undefined') return;
    if (typeof loggedIn !== 'undefined' && !loggedIn) { try { toast('请先登录后再使用命令面板'); } catch (e) {} return; }
    buildPalette();
    if (!paletteEl) return;
    closePaletteForm();
    paletteOpen = true;
    paletteEl.classList.add('show');
    paletteInput.value = '';
    try {
      if ((typeof loggedIn === 'undefined' || loggedIn) && (!capsState.loaded || !capsState.commands.length)) {
        XZCmd.refreshCapabilities();
      }
    } catch (e) {}
    renderPalette('');
    setTimeout(function () { try { paletteInput.focus(); } catch (e) {} }, 20);
  }
  function closePalette() {
    if (!paletteEl) return;
    closePaletteForm();
    paletteOpen = false;
    paletteEl.classList.remove('show');
  }
  function executePaletteItem(id) {
    var cmd = XZCmd.get(id);
    if (!cmd) return;
    closePalette();
    Promise.resolve(XZCmd.exec(cmd, { source: 'text', confirmed: true, fromPalette: true })).then(function (r) {
      if (r && r.reply) { try { if (typeof appendMsg === 'function') appendMsg('ai', r.reply); } catch (e) {} }
      try {
        if (r && r.denied) toast('权限不足：' + r.reply);
        else if (r && r.ok) toast('已执行：' + cmd.title);
        else toast((r && r.reply) || ('执行失败：' + cmd.title));
      } catch (e) {}
    }).catch(function (e) {
      try { if (typeof appendMsg === 'function') appendMsg('ai', '指令执行失败：' + (e && e.message ? e.message : e)); } catch (e2) {}
    });
  }
  function executeRemoteEntry(backendId, params, entry) {
    var meta = (entry && entry.remote) ? entry.remote : getRemoteCapMeta(backendId);
    Promise.resolve(XZCmd.executeRemote(backendId, params || {}, {
      source: 'text', confirmed: false, fromPalette: true, rawText: '', remoteMeta: meta
    })).then(function (r) {
      if (r && r.reply) { try { if (typeof appendMsg === 'function') appendMsg('ai', r.reply); } catch (e) {} }
      try {
        if (r && r.denied) toast('权限不足：' + r.reply);
        else if (r && r.needConfirm) toast('待确认：请回复“确认”执行，或“取消”');
        else if (r && (r.ok || r.executed)) toast('已执行：' + ((entry && entry.title) ? entry.title : backendId));
        else toast((r && r.reply) || ('执行失败：' + backendId));
      } catch (e) {}
    }).catch(function (e) {
      try { if (typeof appendMsg === 'function') appendMsg('ai', '指令执行失败：' + (e && e.message ? e.message : e)); } catch (e2) {}
    });
  }
  function executePaletteEntry(item) {
    if (!item || !item.entry) return;
    var e = item.entry;
    if (e.kind === 'local') { executePaletteItem(e.cmdId); return; }
    var req = requiredParamNames(e.params || {});
    if (req.length) { openPaletteParamForm(e); return; }
    closePaletteForm();
    closePalette();
    executeRemoteEntry(e.backendId, {}, e);
  }
  function submitPaletteAI(query) {
    closePalette();
    var q = String(query || '').trim();
    if (!q) return;
    if (typeof sendChat === 'function') { try { sendChat(q); } catch (e) {} }
    else { try { toast('对话区未就绪'); } catch (e) {} }
  }
  function paletteKeyHandler(e) {
    if ((e.ctrlKey || e.metaKey) && (e.key === 'k' || e.key === 'K')) {
      e.preventDefault();
      e.stopPropagation();
      if (paletteOpen) closePalette(); else openPalette();
      return;
    }
    if (e.key === 'Escape' && paletteOpen) {
      e.preventDefault();
      e.stopPropagation();
      if (paletteFormOpen) { closePaletteForm(); return; }
      closePalette();
    }
  }

  function initSettingsSearch() {
    var inp = byId('setSearch');
    if (!inp) return;
    inp.addEventListener('input', function () { applySettingsFilter(inp.value); });
  }
  function initPermDelegation() {
    document.addEventListener('change', function (e) {
      var t = e.target;
      if (!t || !t.matches) return;
      if (t.matches('[data-perm-master]')) {
        XZPerm.master(t.getAttribute('data-perm-master'), !!t.checked);
      } else if (t.matches('[data-perm]')) {
        var p = String(t.getAttribute('data-perm')).split(':');
        if (p.length === 2) XZPerm.set(p[0], p[1], !!t.checked);
      }
    });
  }
  function initBrowser() {
    if (!IS_BROWSER) return;
    loadCapsCache();
    initSettingsSearch();
    initPermDelegation();
    document.addEventListener('keydown', paletteKeyHandler, true);
    window.addEventListener('xz-settings-open', function () {
      var s = byId('setSearch');
      if (s) s.value = '';
      applySettingsFilter('');
      syncPermUI();
    });
    window.addEventListener('xz-perm-changed', function () { syncPermUI(); });
    function refreshCapsQuiet() {
      try { XZCmd.refreshCapabilities(); } catch (e) {}
    }
    setTimeout(refreshCapsQuiet, 250);
    window.addEventListener('xz-login', function () { setTimeout(refreshCapsQuiet, 120); });
    syncPermUI();
    setTimeout(syncPermUI, 0);
    setTimeout(syncPermUI, 400);
  }

  /* ---------------- 命令注册（全部调用真实能力） ---------------- */
  function registerAllCommands(bus, perm) {
    function addNav(id, title, label, aliases, keywords) {
      bus.register({
        id: id, title: title, group: '导航', aliases: aliases, keywords: keywords || [],
        perm: 'navigate', example: '打开' + label,
        run: function () {
          if (navTo(label)) return '已打开「' + label + '」。';
          return { ok: false, reply: '未能切换到「' + label + '」模块（请确认已登录）。' };
        }
      });
    }

    /* ---- 导航 ---- */
    addNav('nav.assistant', '打开智能助手', '助手', ['助手', '首页', '主页', '对话', '回到助手', '回到首页', '回到主页', '打开助手', '打开首页', '打开主页', '助手首页', 'assistant'], ['home', 'chat']);
    addNav('nav.cases', '打开案件', '案件', ['案件', '案件列表', '案卷', '打开案件', '查看案件', '进入案件', 'cases'], ['case']);
    addNav('nav.persons', '打开人员', '人员', ['人员', '人员列表', '打开人员', '查看人员', 'persons', 'person'], ['嫌疑人', '证人']);
    addNav('nav.evidence', '打开证据', '证据', ['证据', '证据列表', '证物', '打开证据', '查看证据', 'evidence'], ['物证']);
    addNav('nav.documents', '打开文书', '文书', ['文书', '文书列表', '打开文书', '查看文书', 'documents'], ['document']);
    addNav('nav.deadlines', '打开期限', '期限', ['期限', '期限列表', '打开期限', '查看期限', 'deadlines'], ['deadline']);
    addNav('nav.properties', '打开财物', '财物', ['财物', '涉案财物', '打开财物', '财物列表', 'properties'], ['property']);
    addNav('nav.agents', '打开编排', '编排', ['编排', '智能体', 'agent编排', '打开编排', '打开智能体', '编排中心', 'agents'], ['agent', '编排']);
    addNav('nav.meetings', '打开会议', '会议', ['会议', '审讯', '打开会议', '会议列表', 'meetings'], ['meeting']);
    addNav('nav.audit', '打开审计', '审计', ['审计', '审计日志', '打开审计', '查看审计', 'audit'], ['审计链']);

    /* ---- 案件详情 2.0：分区切换与精简/完整模式（命令面板可搜索，Ctrl+K） ---- */
    function addCaseTabCmd(id, title, tabId, aliases) {
      bus.register({
        id: id, title: title, group: '案件与证据', aliases: aliases, keywords: ['案件', '详情', '分区', 'tab', tabId],
        perm: 'navigate', example: title,
        run: function () {
          var v2 = (typeof window !== 'undefined') ? window.XZCaseDetailV2 : null;
          if (!v2 || typeof v2.showTab !== 'function') return { ok: false, reply: '案件详情模块未加载。' };
          var ctl = (typeof v2.getController === 'function') ? v2.getController() : null;
          if (!ctl) return { ok: false, reply: '请先打开案件详情，再切换到「' + title.replace('案件详情：', '') + '」分区。' };
          if (v2.showTab(tabId)) return '已切换到案件详情「' + title.replace('案件详情：', '') + '」分区。';
          return { ok: false, reply: '切换案件详情分区失败。' };
        }
      });
    }
    addCaseTabCmd('case.detail.tab.overview', '案件详情：概览', 'overview', ['案件概览', '案件详情概览', '概览分区', '打开案件概览']);
    addCaseTabCmd('case.detail.tab.scene', '案件详情：证据与现场', 'scene', ['证据与现场', '现场证据', '案件现场分区', '打开证据与现场']);
    addCaseTabCmd('case.detail.tab.review', '案件详情：文书与审查', 'review', ['文书与审查', '卷宗审查分区', '审查分区', '打开文书与审查']);
    addCaseTabCmd('case.detail.tab.related', '案件详情：期限财物', 'related', ['期限财物', '关联期限', '涉案财物分区', '打开期限财物']);
    addCaseTabCmd('case.detail.tab.people', '案件详情：人员时间线', 'people', ['人员时间线', '案件时间线', '涉案人员分区', '打开人员时间线']);
    addCaseTabCmd('case.detail.tab.intel', '案件详情：智能研判', 'intel', ['智能研判', '蜂群研判分区', '知识图谱分区', '打开智能研判']);
    addCaseTabCmd('case.detail.tab.audit', '案件详情：审计', 'audit', ['案件审计', '审计分区', '打开案件审计']);

    /* ---- 新模块直达：在案件详情中定位分区并展开对应卡片（精简模式亦可直达） ---- */
    function addCaseModuleCmd(id, title, tabId, cardId, aliases, keywords) {
      var plain0 = String(title || '').replace(/^案件详情[：:]\s*/, '').replace(/[（(].*?[)）]/g, '').trim();
      var al0 = (aliases || []).slice();
      if (plain0) {
        if (al0.indexOf('打开' + plain0) < 0) al0.push('打开' + plain0);
        if (al0.indexOf('打开' + plain0 + '面板') < 0) al0.push('打开' + plain0 + '面板');
        if (al0.indexOf(plain0) < 0) al0.push(plain0);
      }
      bus.register({
        id: id, title: title, group: '案件与证据', aliases: al0, keywords: (keywords || []).concat(['案件', '详情', '面板', 'card', cardId]),
        perm: 'navigate', example: title,
        run: function () {
          var v2 = (typeof window !== 'undefined') ? window.XZCaseDetailV2 : null;
          if (!v2 || typeof v2.showTab !== 'function') return { ok: false, reply: '案件详情模块未加载。' };
          var ctl = (typeof v2.getController === 'function') ? v2.getController() : null;
          if (!ctl) return { ok: false, reply: '请先打开案件详情，再打开「' + title.replace('案件详情：', '') + '」。' };
          v2.showTab(tabId);
          if (typeof ctl.expandCard === 'function') ctl.expandCard(cardId, true);
          try {
            var el = document.querySelector('.cd2-card[data-cd2-card="' + cardId + '"]');
            if (el && el.scrollIntoView) el.scrollIntoView({ block: 'start', behavior: 'smooth' });
          } catch (e) {}
          return '已打开案件详情「' + title.replace('案件详情：', '') + '」面板。';
        }
      });
    }
    addCaseModuleCmd('case.module.brain', '案件详情：自主侦查大脑', 'intel', 'brain',
      ['自主侦查大脑', '侦查大脑', '自主大脑', '大脑', 'brain', '今日简报'], ['自主', '决策', '简报']);
    addCaseModuleCmd('case.module.health', '案件详情：案件健康度体检', 'intel', 'health',
      ['案件健康度', '健康度', '健康度体检', '体检', 'health', '案件体检'], ['健康', '评分', '整改']);
    addCaseModuleCmd('case.module.testimony', '案件详情：言景核验（证言×3D现场）', 'intel', 'testimony',
      ['言景核验', '证言核验', '证言与现场', '证言×3D现场', '言景', 'testimony', '证言现场核验'], ['证言', '陈述', '3d', '现场', '视线', '遮挡', '距离', '核验']);
    addCaseModuleCmd('case.module.nlu', '案件详情：全流程语义理解（自研 NLU）', 'intel', 'nlu',
      ['语义理解', '自然语言理解', '全流程语义', '意图识别', 'NLU', 'nlu'], ['语义', '理解', '意图', '槽位', '自然语言']);
    addCaseModuleCmd('case.module.multimodal', '案件详情：多模态语义融合中心', 'intel', 'multimodal',
      ['多模态融合', '多模态语义', '多模态理解', '融合中心', 'multimodal'], ['多模态', '融合', '语音', '手语', '唇语', '表情', '冲突']);
    addCaseModuleCmd('case.module.gesture', '案件详情：手势 / 动作 / 手语识别（本地可校准）', 'intel', 'gesture',
      ['手势识别', '手语识别', '动作识别', '手语', '手势', 'gesture', 'sign'], ['手势', '手语', '动作', '校准', '摄像头']);
    addCaseModuleCmd('case.module.face', '案件详情：微表情 / 唇动 / 唇语线索', 'intel', 'face',
      ['微表情', '表情线索', '唇语', '唇动', '静音说话', '唇语识别', 'face'], ['微表情', '唇语', '唇动', '表情', '线索']);
    addCaseModuleCmd('case.module.clues', '案件详情：询问线索时间线（多模态落库）', 'intel', 'clues',
      ['线索时间线', '询问线索', '多模态线索', '线索落库', 'clues'], ['线索', '时间线', '询问', '多模态', '导出']);
    addCaseModuleCmd('case.module.interview', '案件详情：询问/讯问提纲（大模型）', 'intel', 'interview',
      ['询问提纲', '讯问提纲', '提问提纲', 'interview'], ['询问', '讯问', '提纲', '问题', '大模型']);
    addCaseModuleCmd('case.module.smartsearch', '案件详情：全流程智能检索与相似案推荐', 'intel', 'smartsearch',
      ['智能检索', '语义检索', '全流程检索', '相似案', 'smartsearch'], ['检索', '搜索', '相似案', '语义']);
    addCaseModuleCmd('case.module.accessibility', '案件详情：无障碍双向询问（手语/3D数字人/全双工）', 'intel', 'accessibility',
      ['无障碍', '无障碍询问', '无障碍沟通', '手语询问', 'accessibility'], ['无障碍', '手语', '3D数字人', '全双工', '听障']);
    addCaseModuleCmd('case.module.caseqa', '案件详情：案件全知问答（真实数据引用）', 'intel', 'caseqa',
      ['案件问答', '全知问答', '案情问答', '案件QA', 'caseqa'], ['问答', '提问', '案件', '引用']);
    addCaseModuleCmd('case.module.auditpilot', '案件详情：案卷矛盾与缺口巡检（大模型）', 'intel', 'auditpilot',
      ['案卷巡检', '矛盾巡检', '缺口巡检', '案卷体检', 'auditpilot'], ['巡检', '矛盾', '缺口', '整改', '优先级']);
    addCaseModuleCmd('case.module.docgen', '案件详情：文书草稿生成（大模型）', 'intel', 'docgen',
      ['文书草稿', '文书生成', '询问笔录草稿', '案件小结', 'docgen'], ['文书', '草稿', '笔录', '生成']);
    addCaseModuleCmd('case.module.autoclue', '案件详情：多模态线索自动采集器', 'intel', 'autoclue',
      ['线索自动采集', '自动采集', '线索抽取', 'autoclue'], ['线索', '自动', '采集', '抽取']);
    addCaseModuleCmd('case.module.timeline', '案件详情：案件时间线自动重建', 'intel', 'timeline',
      ['时间线', '案件时间线', '时间轴', '时间线重建', 'timeline'], ['时间线', '时间轴', '重建', '阶段', '异常']);
    addCaseModuleCmd('case.module.custody', '案件详情：证据保管链/哈希链审计', 'intel', 'custody',
      ['保管链', '哈希链审计', '证据审计', 'custody'], ['保管链', '哈希', '审计', '证据链', '异常']);
    addCaseModuleCmd('case.module.qtree', '案件详情：案件追问树（大模型）', 'intel', 'qtree',
      ['追问树', '问题树', '追问', 'qtree'], ['追问', '问题', '树', '目的', '依据']);
    addCaseModuleCmd('case.module.transcript', '案件详情：询问实时同传记录', 'intel', 'transcript',
      ['同传记录', '询问记录', '实时字幕', '转写记录', 'transcript'], ['字幕', '语音', '转写', '询问', '摘要']);
    addCaseModuleCmd('case.module.fileroute', '案件详情：证据文件智能分拣与命名', 'intel', 'fileroute',
      ['文件分拣', '智能分拣', '文件命名', '归档命名', 'fileroute'], ['分拣', '命名', '归档', '分类', '文件']);
    addCaseModuleCmd('case.module.patternlink', '案件详情：跨案手法/特征碰撞', 'intel', 'patternlink',
      ['手法碰撞', '跨案碰撞', '特征碰撞', '手法画像', 'patternlink'], ['手法', '跨案', '碰撞', '相似']);
    addCaseModuleCmd('case.module.actionsuggest', '案件详情：今日行动建议（大模型工作台）', 'intel', 'actionsuggest',
      ['今日行动建议', '行动建议', '今日建议', '工作台建议', 'actionsuggest'], ['行动', '建议', '今日', '优先', '待办']);
    addCaseModuleCmd('case.module.voiceask', '案件详情：语音查案 · 全双工', 'intel', 'voiceask',
      ['语音查案', '语音问答', '全双工问答', '语音提问', 'voiceask'], ['语音', '查案', '问答', '全双工']);
    addCaseModuleCmd('case.module.reconreg', '案件详情：重建结果登记为证据', 'intel', 'reconreg',
      ['重建登记', '重建证据登记', '模型登记证据', '登记证据', 'reconreg'], ['重建', '登记', '证据', '哈希', '审计']);
    addCaseModuleCmd('case.module.avatar_guide', '案件详情：现场3D数字人讲解', 'intel', 'avatar_guide',
      ['数字人讲解', '3D讲解', '现场讲解', '手语讲解', 'avatar_guide'], ['数字人', '讲解', '3d', '语音', '手语']);
    addCaseModuleCmd('case.module.spacetime', '案件详情：时空轨迹可达性核验', 'intel', 'spacetime',
      ['时空核验', '可达性', '时空可达', '轨迹核验', 'spacetime'], ['时空', '可达', '轨迹', '同现', '速度']);
    addCaseModuleCmd('case.module.deadlinewatch', '案件详情：法定期限督办看板', 'intel', 'deadlinewatch',
      ['期限督办', '法定期限', '期限看板', '期限预警', 'deadlinewatch'], ['期限', '督办', '逾期', '预警', '紧急']);
    addCaseModuleCmd('case.module.eventingest', '案件详情：多源事件归集（哈希链）', 'intel', 'eventingest',
      ['事件归集', '事件入库', '多源事件', 'eventingest'], ['事件', '归集', '入库', '哈希链', '审计']);
    addCaseModuleCmd('case.module.casebrief', '案件详情：案件一页纸简报', 'intel', 'casebrief',
      ['一页纸简报', '案件简报', '一页纸', '简报生成', 'casebrief'], ['简报', '一页纸', '要点', '进展', '风险']);
    addCaseModuleCmd('case.module.swarmpanel', '案件详情：蜂群专案组（多角色协同研判）', 'intel', 'swarmpanel',
      ['蜂群专案组', '专案组', '多角色研判', '协同研判', 'swarmpanel'], ['蜂群', '专案组', '角色', '研判', '裁决', '争议']);
    addCaseModuleCmd('case.module.interroguard', '案件详情：讯问合规实时护航', 'intel', 'interroguard',
      ['讯问合规', '合规护航', '讯问检查', '审讯合规', 'interroguard'], ['讯问', '合规', '诱导', '威胁', '权利', '时长']);
    addCaseModuleCmd('case.module.contradict', '案件详情：口供/陈述矛盾矩阵', 'intel', 'contradict',
      ['口供矛盾', '矛盾矩阵', '陈述矛盾', '笔录矛盾', 'contradict'], ['口供', '矛盾', '陈述', '笔录', '比对']);
    addCaseModuleCmd('case.module.evidgaps', '案件详情：待补证据清单', 'intel', 'evidgaps',
      ['待补证据', '证据清单', '应取未取', '取证建议', 'evidgaps'], ['证据', '待补', '取证', '清单', '缺项']);
    addCaseModuleCmd('case.module.edata', '案件详情：多源电子数据解析', 'intel', 'edata',
      ['电子数据', '话单分析', '流水分析', '聊天记录解析', 'edata'], ['话单', '流水', '账单', '聊天记录', '电子数据', '解析']);
    addCaseModuleCmd('case.module.crosscam', '案件详情：跨镜轨迹串联', 'intel', 'crosscam',
      ['跨镜轨迹', '轨迹串联', '跨摄像头', '监控串联', 'crosscam'], ['跨镜', '轨迹', '摄像头', '串联', '监控']);
    addCaseModuleCmd('case.module.graphreason', '案件详情：关系/资金图谱推理', 'intel', 'graphreason',
      ['关系图谱', '资金图谱', '图谱推理', '团伙分析', 'graphreason'], ['关系', '图谱', '资金', '团伙', '中心节点', '闭环']);
    addCaseModuleCmd('case.module.mocktrial', '案件详情：审查预演/质证沙盘', 'intel', 'mocktrial',
      ['审查预演', '质证沙盘', '质证预演', '模拟庭审', 'mocktrial'], ['质证', '预演', '检方', '辩方', '薄弱点']);
    addCaseModuleCmd('case.module.signdict', '案件详情：手语词典管理与校验', 'intel', 'signdict',
      ['手语词典', '手语词表', '词典管理', '手语导入', 'signdict'], ['手语', '词典', '导入', '校验', '词表']);
    addCaseModuleCmd('case.module.syncconflict', '案件详情：跨端同步冲突中心', 'intel', 'syncconflict',
      ['同步冲突', '冲突中心', '多端冲突', '同步冲突中心', 'syncconflict'], ['同步', '冲突', '合并', '多端', '解决']);
    addCaseModuleCmd('case.module.casefile', '案件详情：卷宗一键组卷/归档体检', 'intel', 'casefile',
      ['卷宗组卷', '组卷', '归档体检', '卷内目录', 'casefile'], ['卷宗', '组卷', '归档', '目录', '页码']);
    addCaseModuleCmd('case.module.caseaudit', '案件详情：案件终检报告', 'intel', 'caseaudit',
      ['案件终检', '终检报告', '终检', '案件体检', 'caseaudit'], ['终检', '体检', '整改', '风险', '建议']);
    addCaseModuleCmd('case.module.proactive', '案件详情：案件主动助手', 'intel', 'proactive',
      ['主动助手', '主动提醒', '提醒中心', '案件提醒', 'proactive'], ['主动', '提醒', '期限', '待办', '已读']);
    addCaseModuleCmd('case.module.reconqa', '案件详情：现场重建质检/补拍建议', 'intel', 'reconqa',
      ['重建质检', '补拍建议', '重建质量', '扫描质检', 'reconqa'], ['重建', '质检', '补拍', '比例尺', '扫描']);
    addCaseModuleCmd('case.module.memkg', '案件详情：长期记忆/知识库沉淀', 'intel', 'memkg',
      ['记忆知识库', '知识库沉淀', '经验沉淀', '记忆检索', 'memkg'], ['记忆', '知识库', '沉淀', '检索', '经验']);
    addCaseModuleCmd('case.module.autopilot', '案件详情：Auto-Pilot 跨模块编排', 'intel', 'autopilot',
      ['Auto-Pilot', '自动编排', '智能编排', '一句话编排', 'autopilot'], ['自动', '编排', '一句话', '计划', '执行']);
    addCaseModuleCmd('case.module.doccheck', '案件详情：文书合规校验', 'intel', 'doccheck',
      ['文书合规', '合规校验', '文书检查', '文书校对', 'doccheck'], ['文书', '合规', '校验', '占位符', '要素']);
    addCaseModuleCmd('case.module.graphview', '案件详情：案情知识图谱可视化', 'intel', 'graphview',
      ['知识图谱', '图谱可视化', '关系图', '图谱面板', 'graphview'], ['图谱', '可视化', '节点', '关系', '导出']);
    addCaseModuleCmd('case.module.voiceauto', '案件详情：全局语音助手（Auto-Pilot）', 'intel', 'voiceauto',
      ['语音助手', '全局语音', '语音编排', '语音Auto-Pilot', 'voiceauto'], ['语音', '助手', '助手编排', '全双工', '播报']);
    addCaseModuleCmd('case.module.sigloc', '案件详情：应急信号定位（星闪/蓝牙/Wi-Fi 多机交叉）', 'intel', 'sigloc',
      ['应急信号定位', '信号定位', '无线定位', '星闪定位', '蓝牙定位', '搜救定位', '交叉定位', '找报警人', '找嫌疑人', '雷达定位', 'sigloc'], ['定位', '信号', '星闪', '蓝牙', 'wifi', '搜救', '报警人', '嫌疑人', '雷达', '生命探测', '矢量']);
    /* 语音/文字直达：打开信号定位面板并立即求解（优先 /sigloc/nl 语义解析，失败回退确定性求解） */
    bus.register({
      id: 'case.sigloc.solve', title: '应急信号定位：立即求解/语音定位', group: '案件与证据',
      aliases: ['立即定位', '开始定位', '信号定位求解', '求解信号位置', '定位报警人', '定位嫌疑人', '找报警人位置', '找嫌疑人位置', '语音定位', '语义定位', '用语音定位', '交叉定位求解', 'sigloc solve'],
      keywords: ['定位', '信号', '星闪', '蓝牙', 'wifi', '搜救', '报警人', '嫌疑人', '生命探测', '语音'],
      perm: 'navigate', example: '用两台闻简交叉定位报警人的手表',
      run: function (ctx) {
        var v2 = (typeof window !== 'undefined') ? window.XZCaseDetailV2 : null;
        var ctl = (v2 && typeof v2.getController === 'function') ? v2.getController() : null;
        if (!ctl) return { ok: false, reply: '请先打开案件详情，再开始信号定位。' };
        if (v2 && typeof v2.showTab === 'function') v2.showTab('intel');
        if (typeof ctl.expandCard === 'function') ctl.expandCard('sigloc', true);
        try {
          var el = document.querySelector('.cd2-card[data-cd2-card="sigloc"]');
          if (el && el.scrollIntoView) el.scrollIntoView({ block: 'start', behavior: 'smooth' });
        } catch (e) {}
        var sl = (typeof window !== 'undefined') ? window.XzSigLoc : null;
        if (!sl) return { ok: false, reply: '应急信号定位模块未加载。' };
        var raw = (ctx && (ctx.rawText || ctx.text)) || '';
        var p = raw ? ((typeof sl.voiceSolve === 'function') ? sl.voiceSolve(raw) : sl.solveCurrent()) : sl.solveCurrent();
        return Promise.resolve(p).then(function (r) {
          if (r && r.ok) return { ok: true, reply: r.reply || '信号定位已完成。' };
          return { ok: false, reply: (r && r.reply) || '信号定位未完成（请检查采集/台站坐标/目标信号）。' };
        });
      }
    });
    addCaseModuleCmd('case.module.equip', '案件详情：警用装备智能中枢（全类别装备/语义调度/蜂群任务）', 'intel', 'equip',
      ['警用装备', '装备中枢', '智能装备', '装备调度', '无人机', '机器狗', '无人船', '布控球', '执法记录仪', '热成像', '电子脚环', 'AR眼镜', 'PDT', '对讲机', '警车', '指挥车', '生命探测仪', '装备', 'equip'], ['装备', '警用', '设备', '调度', '联动', '蜂群', '巡检', '无人机', '机器狗', '布控球', '热成像']);
    /* 语音/文字直达：打开装备中枢并用大模型语义调度装备 */
    bus.register({
      id: 'case.equip.nl', title: '警用装备中枢：语音/语义调度装备', group: '案件与证据',
      aliases: ['调度装备', '装备执行', '让无人机', '派无人机', '让布控球', '让机器狗', '装备协同', '多设备联动', '语义装备', '语音调度装备', '设备联动', 'equip nl'],
      keywords: ['装备', '无人机', '机器狗', '布控球', '执法记录仪', '热成像', '生命探测', '对讲机', '警车', '电子脚环', 'AR眼镜', '联动', '调度'],
      perm: 'navigate', example: '让无人机起飞去东侧热成像搜索，布控球抓拍，执法记录仪录像',
      run: function (ctx) {
        var v2 = (typeof window !== 'undefined') ? window.XZCaseDetailV2 : null;
        var ctl = (v2 && typeof v2.getController === 'function') ? v2.getController() : null;
        if (!ctl) return { ok: false, reply: '请先打开案件详情，再调度警用装备。' };
        if (v2 && typeof v2.showTab === 'function') v2.showTab('intel');
        if (typeof ctl.expandCard === 'function') ctl.expandCard('equip', true);
        try {
          var el = document.querySelector('.cd2-card[data-cd2-card="equip"]');
          if (el && el.scrollIntoView) el.scrollIntoView({ block: 'start', behavior: 'smooth' });
        } catch (e) {}
        var eq = (typeof window !== 'undefined') ? window.XzEquip : null;
        if (!eq) return { ok: false, reply: '警用装备中枢模块未加载。' };
        var raw = (ctx && (ctx.rawText || ctx.text)) || '';
        return Promise.resolve(eq.voiceAsk(raw || '根据当前案件和已接入装备执行刑侦全流程装备协同任务')).then(function (r) {
          if (r && r.ok) return { ok: true, reply: r.reply || '警用装备调度完成。' };
          return { ok: false, reply: (r && r.reply) || '未能完成装备调度（请检查装备接入 / 大模型配置）。' };
        });
      }
    });
    addCaseModuleCmd('case.module.portrait', '案件详情：模拟画像室（嫌疑人/物证/车辆/现场还原）', 'intel', 'portrait',
      ['模拟画像', '模拟画像室', '画像室', '嫌疑人画像', '画像拼图', '拼图画像', '物证画像', '车辆画像', '现场还原图', '模拟画像制作', 'portrait'],
      ['画像', '模拟画像', '拼图', '描述', '目击者', '群众', '长相', '外貌', '嫌疑人', '车辆', '物证', '还原图', '现场还原', '精修']);
    /* 语音/文字直达：打开模拟画像室 → 按口述解析特征/现场结构 → 自动生成（AI 精修画像或现场还原图） */
    bus.register({
      id: 'case.portrait.nl', title: '模拟画像室：口述描述→解析→AI 精修画像/现场还原图', group: '案件与证据',
      aliases: ['模拟画像', '画画像', '画像', '画嫌疑人', '嫌疑人画像', '目击者描述画嫌疑人', '根据描述画嫌疑人', '群众描述画嫌疑人', '拼图画像', '车辆画像', '画一辆车', '物证画像', '现场还原图', '还原现场瞬间', '案发瞬间还原', '现场场景还原', '画像精修', 'AI精修画像', 'portrait'],
      keywords: ['画像', '模拟画像', '拼图', '描述', '目击者', '群众', '长相', '外貌', '嫌疑人', '车辆', '交通工具', '物证', '还原图', '现场还原', '现场', '瞬间', '精修', '被害人'],
      perm: 'navigate', example: '根据目击者描述画嫌疑人：男，三十多岁，圆脸，短头发偏分，戴黑框眼镜，穿深蓝色夹克',
      run: function (ctx) {
        var pt = (typeof window !== 'undefined') ? window.XzPortrait : null;
        if (!pt || typeof pt.nlSolve !== 'function') return { ok: false, reply: '模拟画像模块未加载。' };
        var raw = String((ctx && (ctx.rawText || ctx.text)) || '').trim();
        if (!raw) { try { pt.open(); } catch (e0) {} return { ok: true, reply: '已打开模拟画像室，请输入目击者描述后点「AI 解析」。' }; }
        return Promise.resolve(pt.nlSolve(raw, { autoGenerate: true })).then(function (r) {
          return { ok: !!(r && r.ok), reply: (r && r.reply) || '模拟画像处理完成。' };
        }).catch(function (e) { return { ok: false, reply: '模拟画像处理失败：' + (e && e.message ? e.message : e) }; });
      }
    });
    /* ---- 画像成果跨功能联动：画像 → 言景核验 / 动态还原 / 推演沙盘 / 场景3D / 现场还原 ---- */
    function portraitCaseCtl() {
      var v2 = (typeof window !== 'undefined') ? window.XZCaseDetailV2 : null;
      var ctl = (v2 && typeof v2.getController === 'function') ? v2.getController() : null;
      return (ctl && !ctl.disposed) ? ctl : null;
    }
    function openCaseCardForCurrent(cardId, tabId) {
      var v2 = (typeof window !== 'undefined') ? window.XZCaseDetailV2 : null;
      var ctl = portraitCaseCtl();
      if (!v2 || !ctl) return false;
      if (typeof v2.showTab === 'function') v2.showTab(tabId || 'intel');
      if (typeof ctl.expandCard === 'function') ctl.expandCard(cardId, true);
      try {
        var el = document.querySelector('.cd2-card[data-cd2-card="' + cardId + '"]');
        if (el && el.scrollIntoView) el.scrollIntoView({ block: 'start', behavior: 'smooth' });
      } catch (e) {}
      return true;
    }
    function openScene3DForCurrent() {
      var ctl = portraitCaseCtl();
      if (!ctl) return false;
      var api = (typeof window !== 'undefined') ? window.__XZScene3D : null;
      if (!api || typeof api.open !== 'function') return false;
      var cid = String(ctl.caseId || '');
      var sel = document.getElementById('s3Case');
      if (sel && cid) {
        try {
          var has = Array.prototype.some.call(sel.options || [], function (o) { return o.value === cid; });
          if (has) sel.value = cid;
        } catch (e) {}
      }
      try { api.open(); } catch (e2) { return false; }
      if (cid) setTimeout(function () {
        try {
          var s = document.getElementById('s3Case');
          if (s && Array.prototype.some.call(s.options || [], function (o) { return o.value === cid; })) {
            if (s.value !== cid) { s.value = cid; s.dispatchEvent(new Event('change')); }
          }
        } catch (e3) {}
      }, 700);
      return true;
    }
    function openDynamicReenactForCurrent() {
      if (!openScene3DForCurrent()) return false;
      setTimeout(function () {
        try {
          var btn = document.getElementById('s3DynBtn');
          if (btn) btn.click();
          if (window.XzInnovReenact && typeof window.XzInnovReenact.refresh === 'function') window.XzInnovReenact.refresh();
        } catch (e) {}
      }, 900);
      return true;
    }
    bus.register({
      id: 'case.portrait.to.testimony', title: '画像联动：携带画像开展言景核验（证言×3D现场）', group: '案件与证据',
      aliases: ['画像言景核验', '画像核验证言', '画像联动言景核验', '画像带入言景核验', '用画像核验', '画像→言景核验', '画像转言景核验', '模拟画像言景核验', '画像证言核验'],
      keywords: ['画像', '言景', '核验', '证言', '现场', '联动'],
      perm: 'navigate', example: '用当前案件的模拟画像开展言景核验',
      run: function () {
        if (!openCaseCardForCurrent('testimony', 'intel')) return { ok: false, reply: '请先打开案件详情，再开展言景核验。' };
        return { ok: true, reply: '已进入本案「言景核验」，可结合模拟画像与证言核对 3D 现场一致性（视线/遮挡/距离/位置）。' };
      }
    });
    bus.register({
      id: 'case.portrait.to.reenact', title: '画像联动：打开现场3D动态还原/现场重演', group: '案件与证据',
      aliases: ['画像动态还原', '画像动态重演', '画像→动态还原', '画像→动态重演', '画像现场重演', '画像联动动态还原', '画像还原现场经过', '画像转动态还原', '模拟画像动态还原'],
      keywords: ['画像', '动态还原', '动态重演', '现场3d', '重演', '联动'],
      perm: 'navigate', example: '根据当前案件画像打开动态还原',
      run: function () {
        if (!openDynamicReenactForCurrent()) return { ok: false, reply: '无法打开现场3D动态还原：请先打开案件详情并确认现场3D模块已加载。' };
        return { ok: true, reply: '已打开本案现场3D并进入「动态还原」面板，可基于案件证据与画像推演嫌疑人动作/证物运动。' };
      }
    });
    bus.register({
      id: 'case.portrait.to.sandbox', title: '画像联动：打开智能假设推演/时空沙盘', group: '案件与证据',
      aliases: ['画像推演沙盘', '画像→推演沙盘', '画像联动沙盘', '画像转推演沙盘', '模拟画像推演沙盘', '画像时空沙盘', '画像假设推演', '沙盘推演画像'],
      keywords: ['画像', '推演', '沙盘', '假设', '时空', '联动'],
      perm: 'navigate', example: '用当前案件的画像打开推演沙盘',
      run: function () {
        if (!openCaseCardForCurrent('sandbox', 'intel')) return { ok: false, reply: '请先打开案件详情，再打开推演沙盘。' };
        return { ok: true, reply: '已打开本案「智能假设推演/时空沙盘」，可结合画像特征做时空与假设推演。' };
      }
    });
    bus.register({
      id: 'case.portrait.to.scene3d', title: '画像联动：打开本案现场3D/场景三维', group: '场景3D',
      aliases: ['画像场景3d', '画像→现场3d', '画像→场景3d', '画像联动现场3d', '画像现场三维', '画像转场景3d', '画像三维现场'],
      keywords: ['画像', '场景3d', '现场3d', '三维', '联动'],
      perm: 'navigate', example: '根据当前案件画像打开现场3D',
      run: function () {
        if (!openScene3DForCurrent()) return { ok: false, reply: '无法打开现场3D：请先打开案件详情并确认现场3D模块已加载。' };
        return { ok: true, reply: '已打开本案现场3D，可结合模拟画像核对现场空间。' };
      }
    });
    bus.register({
      id: 'case.portrait.to.scene_recon', title: '画像联动：打开模拟画像室并切到现场还原图', group: '案件与证据',
      aliases: ['画像现场还原图', '画像→现场还原图', '画像生成现场还原', '画像联动现场还原', '画像转现场还原', '画像现场还原', '模拟画像现场还原图'],
      keywords: ['画像', '现场还原图', '现场还原', '还原图', '联动'],
      perm: 'navigate', example: '用当前案件画像生成现场还原图',
      run: function () {
        var pt = (typeof window !== 'undefined') ? window.XzPortrait : null;
        if (!pt || typeof pt.open !== 'function') return { ok: false, reply: '模拟画像模块未加载。' };
        var ctl = portraitCaseCtl();
        var cid = ctl ? String(ctl.caseId || '') : '';
        return Promise.resolve(pt.open(cid || undefined)).then(function () {
          try {
            var tabs = document.querySelectorAll('#xzPortraitBody .pt-tabs .pt-tab');
            if (tabs && tabs.length >= 4) tabs[3].click();
          } catch (e) {}
          return { ok: true, reply: '已打开模拟画像室并进入「现场还原」页签，可按口述生成多人/多物/多车现场还原图。' };
        }).catch(function (e) { return { ok: false, reply: '打开模拟画像室失败：' + (e && e.message ? e.message : e) }; });
      }
    });
    addCaseModuleCmd('case.module.link', '案件详情：跨案件串并', 'intel', 'link',
      ['跨案件串并', '串并', '并案', '并案发现', '串并案', 'link'], ['串并', '并案', '跨案']);
    addCaseModuleCmd('case.module.sandbox', '案件详情：智能假设推演 / 时空沙盘', 'intel', 'sandbox',
      ['智能假设推演', '假设推演', '时空沙盘', '沙盘', '假设空间', 'sandbox'], ['假设', '推演', '沙盘']);
    addCaseModuleCmd('case.module.surveil', '案件详情：监控视频智能分析', 'intel', 'surveil',
      ['监控视频智能分析', '监控分析', '监控视频', '视频分析', 'surveil'], ['监控', '视频', '抽帧']);
    addCaseModuleCmd('case.module.memory', '案件详情：记忆与知识库', 'intel', 'memory',
      ['记忆与知识库', '长期记忆', '记忆检索', '知识库', 'memory'], ['记忆', '语义', '检索', '知识库']);
    addCaseModuleCmd('case.module.recon', '案件详情：三维现场重建（照片重建）', 'scene', 'recon',
      ['三维现场重建', '照片重建', '照片建模', '现场重建', '3dgs重建', 'reconstruction'], ['重建', '照片', '视频', '3dgs']);
    addCaseModuleCmd('case.module.evidenceList', '案件详情：本案关联证据', 'scene', 'evidenceList',
      ['关联证据', '证据列表', '本案证据', '案件证据列表', 'evidenceList'], ['证据', '列表', '关联']);
    addCaseModuleCmd('case.module.cap', '案件详情：移动采集（闻简回传）', 'scene', 'cap',
      ['移动采集', '闻简回传', '手机采集', '移动端采集', 'cap'], ['移动', '采集', '闻简', '回传']);
    addCaseModuleCmd('case.module.cp', '案件详情：采集会话与卷宗工作台', 'scene', 'cp',
      ['采集会话', '卷宗工作台', '采集工作台', 'cp'], ['采集', '会话', '卷宗', '工作台']);
    addCaseModuleCmd('case.module.wjs', '案件详情：闻简动态', 'scene', 'wjs',
      ['闻简动态', '闻简活动', '手机动态', 'wjs'], ['闻简', '动态', '活动']);
    addCaseModuleCmd('case.module.scan', '案件详情：多设备协同扫描', 'scene', 'scan',
      ['多设备协同扫描', '协同扫描', '扫描会话', 'scan'], ['扫描', '多设备', '协同']);
    addCaseModuleCmd('case.module.push', '案件详情：闻简主动推送', 'scene', 'push',
      ['闻简主动推送', '闻简推送', '主动推送', 'push'], ['闻简', '推送', '主动']);
    addCaseModuleCmd('case.module.review', '案件详情：卷宗六维审查与智能补正', 'review', 'review',
      ['卷宗六维审查', '六维审查', '审查补正', '智能补正', 'review'], ['六维', '审查', '补正', '卷宗']);
    addCaseModuleCmd('case.module.docsList', '案件详情：本案关联文书', 'review', 'docsList',
      ['关联文书', '文书列表', '本案文书', 'docsList'], ['文书', '列表', '关联']);
    addCaseModuleCmd('case.module.hy', '案件详情：假设空间与反证分析', 'review', 'hy',
      ['假设空间', '反证分析', '反证', 'hy'], ['假设', '反证', '分析']);
    addCaseModuleCmd('case.module.cite', '案件详情：AI 结论引用校验', 'review', 'cite',
      ['引用校验', '结论引用校验', 'ai结论引用', 'cite'], ['引用', '校验', '结论']);
    addCaseModuleCmd('case.module.compliance', '案件详情：合规导出（哈希清单/OFD/PDF/A/卷宗打包）', 'review', 'compliance',
      ['合规导出', '卷宗打包', 'ofd导出', 'pdfa导出', '哈希清单', 'compliance'], ['导出', '合规', '卷宗', '打包', '哈希']);
    addCaseModuleCmd('case.module.deadlinesList', '案件详情：本案关联期限与强制措施', 'related', 'deadlinesList',
      ['关联期限', '期限列表', '强制措施', 'deadlinesList'], ['期限', '列表', '强制措施']);
    addCaseModuleCmd('case.module.propertiesList', '案件详情：本案涉案财物', 'related', 'propertiesList',
      ['涉案财物', '财物列表', 'propertiesList'], ['财物', '列表', '涉案']);
    addCaseModuleCmd('case.module.omni', '案件详情：全能中枢（统一入口与自主协同）', 'intel', 'omni',
      ['全能中枢', '统一入口', '自主协同', 'omni'], ['中枢', '统一', '入口', '协同']);
    addCaseModuleCmd('case.module.kg', '案件详情：案件全景知识图谱', 'intel', 'kg',
      ['全景知识图谱', '案件知识图谱', '知识图谱', 'kg'], ['知识图谱', '图谱', '全景']);
    addCaseModuleCmd('case.module.swarm', '案件详情：蜂群智能研判', 'intel', 'swarm',
      ['蜂群智能研判', '蜂群研判', '蜂群', 'swarm'], ['蜂群', '研判']);
    addCaseModuleCmd('case.module.todos', '案件详情：Agent 任务清单', 'intel', 'todos',
      ['agent任务清单', '办案待办', '任务清单', 'todos'], ['任务', '清单', '待办']);
    addCaseModuleCmd('case.module.caremem', '案件详情：案件记忆（Agent）', 'intel', 'caremem',
      ['案件记忆', 'agent记忆', 'caremem'], ['记忆', '案件', 'agent']);
    addCaseModuleCmd('case.module.usage', '案件详情：Agent 用量与预算', 'intel', 'usage',
      ['agent用量', '用量预算', '预算', 'usage'], ['用量', '预算', '费用']);
    addCaseModuleCmd('case.module.reflect', '案件详情：AI 复核记录', 'intel', 'reflect',
      ['复核记录', 'ai复核', '反思复核', 'reflect'], ['复核', '记录', '反思']);
    bus.register({
      id: 'scene.world', title: '打开实景世界', group: '场景3D',
      aliases: ['实景世界', '打开实景世界', '进入实景世界', '现场世界', '三维世界', '世界探索', '3dgs世界'],
      keywords: ['world', '实景', '3dgs', '世界'], perm: 'scene', example: '打开实景世界',
      run: function () {
        var v2 = (typeof window !== 'undefined') ? window.XZCaseDetailV2 : null;
        var ctl = (v2 && typeof v2.getController === 'function') ? v2.getController() : null;
        if (ctl && typeof ctl.openWorld === 'function') { ctl.openWorld(); return '已打开当前案件的实景世界。'; }
        return { ok: false, reply: '请先打开案件详情，再打开实景世界。' };
      }
    });
    bus.register({
      id: 'case.detail.mode.compact', title: '案件详情切换精简模式', group: '案件与证据',
      aliases: ['精简模式', '案件详情精简', '详情精简模式', '简洁模式', '收起所有面板'], keywords: ['compact', '精简', '详情'],
      perm: 'navigate', example: '案件详情切换精简模式',
      run: function () {
        var v2 = (typeof window !== 'undefined') ? window.XZCaseDetailV2 : null;
        if (!v2 || typeof v2.setMode !== 'function') return { ok: false, reply: '案件详情模块未加载。' };
        v2.setMode('compact');
        var ctl = (typeof v2.getController === 'function') ? v2.getController() : null;
        return ctl ? '案件详情已切换为精简模式（仅显示摘要卡与一键入口）。' : '已设置案件详情默认使用精简模式。';
      }
    });
    bus.register({
      id: 'case.detail.mode.full', title: '案件详情切换完整模式', group: '案件与证据',
      aliases: ['完整模式', '案件详情完整', '详情完整模式', '展开所有面板'], keywords: ['full', '完整', '详情'],
      perm: 'navigate', example: '案件详情切换完整模式',
      run: function () {
        var v2 = (typeof window !== 'undefined') ? window.XZCaseDetailV2 : null;
        if (!v2 || typeof v2.setMode !== 'function') return { ok: false, reply: '案件详情模块未加载。' };
        v2.setMode('full');
        var ctl = (typeof v2.getController === 'function') ? v2.getController() : null;
        return ctl ? '案件详情已切换为完整模式（进入分区自动展开全部面板）。' : '已设置案件详情默认使用完整模式。';
      }
    });

    /* ---- 场景 3D ---- */
    bus.register({
      id: 'scene.open', title: '进入现场3D', group: '场景3D',
      aliases: ['进入现场3d', '打开现场3d', '现场3d', '现场模拟', '三维现场', '3d现场', '现场三维', '看现场', '进入3d', '打开三维', '进入三维', '打开现场', '打开现场三维', '现场三维浏览'],
      keywords: ['3d', 'scene', '现场'],
      perm: 'scene', example: '进入现场3D',
      run: function () {
        var api = sceneApi();
        if (!api) return { ok: false, reply: '现场3D模块未加载。' };
        api.open();
        return '已进入现场 3D（全屏）。可拖动旋转、滚轮缩放，或说“退出全屏”“自动制图”。';
      }
    });
    bus.register({
      id: 'scene.close', title: '退出现场3D', group: '场景3D',
      aliases: ['退出现场3d', '关闭现场3d', '退出现场', '关闭三维', '关闭现场', '退出现场三维', '退出三维现场', '关掉现场3d'],
      keywords: ['3d', '退出', '场景'], perm: 'scene', example: '退出现场3D',
      run: function () {
        var api = sceneApi();
        if (!api) return { ok: false, reply: '现场3D模块未加载。' };
        if (!sceneOpenNow()) return '现场 3D 当前未打开。';
        api.close();
        return '已退出现场 3D。';
      }
    });
    bus.register({
      id: 'scene.fullscreen.on', title: '全屏浏览', group: '场景3D',
      aliases: ['全屏', '打开全屏', '进入全屏', '全屏浏览', '横屏全屏', '全屏显示'],
      keywords: ['fullscreen', '全屏'], perm: 'scene', example: '全屏',
      run: function () {
        var api = ensureScene();
        if (!api) return { ok: false, reply: '现场3D模块未加载。' };
        api.fullscreen(true);
        return '已进入全屏浏览。';
      }
    });
    bus.register({
      id: 'scene.fullscreen.off', title: '退出全屏', group: '场景3D',
      aliases: ['退出全屏', '关闭全屏', '还原窗口', '取消全屏', '退出全屏浏览'],
      keywords: ['fullscreen', '还原'], perm: 'scene', example: '退出全屏',
      run: function () {
        var api = sceneApi();
        if (!api) return { ok: false, reply: '现场3D模块未加载。' };
        if (!sceneOpenNow()) return '现场 3D 当前未打开。';
        api.fullscreen(false);
        return '已退出全屏。';
      }
    });
    bus.register({
      id: 'scene.fullscreen.toggle', title: '切换全屏', group: '场景3D',
      aliases: ['切换全屏', '全屏切换', '全屏开关'],
      keywords: ['toggle', 'fullscreen'], perm: 'scene', example: '切换全屏',
      run: function () {
        var api = ensureScene();
        if (!api) return { ok: false, reply: '现场3D模块未加载。' };
        var layer = byId('scene3dLayer');
        var on = !(layer && layer.classList.contains('fullscreen'));
        api.fullscreen(on);
        return on ? '已切换为全屏浏览。' : '已退出全屏。';
      }
    });
    bus.register({
      id: 'scene.quality.hd', title: '高清画质', group: '场景3D',
      aliases: ['高清画质', '高清', '切换高清', '开启高清', '高画质', '泼溅', '高画质模式', '高清模式'],
      keywords: ['splat', 'hd', '3dgs', '画质'], perm: 'scene', example: '高清画质',
      run: function () {
        var api = ensureScene();
        if (!api) return { ok: false, reply: '现场3D模块未加载。' };
        var b = byId('s3Quality');
        if (!b) return { ok: false, reply: '画质按钮未就绪。' };
        if (String(b.textContent || '').indexOf('高清') >= 0) return '当前已是高清画质（3DGS 泼溅）。';
        b.click();
        return '已切换为高清画质（3DGS 泼溅，拖动时自动流畅预览）。';
      }
    });
    bus.register({
      id: 'scene.quality.smooth', title: '流畅画质', group: '场景3D',
      aliases: ['流畅画质', '流畅', '切换流畅', '流畅模式', '低画质', '点云画质', '点云模式'],
      keywords: ['point', 'smooth', '画质'], perm: 'scene', example: '流畅画质',
      run: function () {
        var api = ensureScene();
        if (!api) return { ok: false, reply: '现场3D模块未加载。' };
        var b = byId('s3Quality');
        if (!b) return { ok: false, reply: '画质按钮未就绪。' };
        if (String(b.textContent || '').indexOf('流畅') >= 0) return '当前已是流畅画质（点云）。';
        b.click();
        return '已切换为流畅画质（点云模式）。';
      }
    });
    bus.register({
      id: 'scene.plan', title: '自动制图', group: '场景3D',
      aliases: ['自动制图', '平面图', '房屋平面图', '打开平面图', '生成平面图', '制图', '环境图', '示意图', '自动生成平面图', '平面图自动生成'],
      keywords: ['plan', 'floor', '制图'], perm: 'scene', example: '自动制图',
      run: function () {
        var api = sceneApi();
        if (!api) return { ok: false, reply: '现场3D模块未加载。' };
        var wasOpen = sceneOpenNow();
        if (!wasOpen) api.open();
        api.plan.open();
        var layer = byId('planLayer');
        if (layer && layer.classList.contains('show')) return '已打开自动制图（房屋平面图）。';
        return wasOpen
          ? { ok: false, reply: '尚未加载三维模型，无法自动制图；请先选择案件并等待模型加载完成。' }
          : '已进入现场3D；模型加载完成后请再说“自动制图”。';
      }
    });
    bus.register({
      id: 'interact.gesture.on', title: '开启手势控制', group: '交互',
      aliases: ['开启手势控制', '打开手势控制', '开启手势', '启动手势', '手势控制', '手势识别', '打开手势识别', '开始手势'],
      keywords: ['gesture', '手势', '摄像头'], perm: 'scene', example: '开启手势控制',
      run: function () {
        var api = ensureScene();
        if (!api) return { ok: false, reply: '现场3D模块未加载。' };
        api.gesture.start();
        return '已开启手势控制（摄像头离线识别；面板中可设置手势指令权限）。';
      }
    });
    bus.register({
      id: 'interact.gesture.off', title: '关闭手势控制', group: '交互',
      aliases: ['关闭手势控制', '关闭手势', '退出手势', '停止手势', '停止手势控制', '关掉手势', '手势控制关闭'],
      keywords: ['gesture', '手势'], perm: 'scene', example: '关闭手势控制',
      run: function () {
        var api = sceneApi();
        if (!api) return { ok: false, reply: '现场3D模块未加载。' };
        api.gesture.stop();
        return '已关闭手势控制。';
      }
    });
    bus.register({
      id: 'scene.voice.on', title: '开启场景语音控制', group: '场景3D',
      aliases: ['开启语音控制', '打开语音控制', '现场语音控制', '3d语音控制', '三维语音控制', '打开现场语音', '语音控制', '现场语音'],
      keywords: ['voice', '3d语音'], perm: 'scene', example: '开启语音控制',
      run: function () {
        var api = ensureScene();
        if (!api) return { ok: false, reply: '现场3D模块未加载。' };
        var btn = byId('s3VoiceBtn');
        if (!btn) return { ok: false, reply: '现场3D语音入口未就绪。' };
        btn.click();
        return '已打开现场3D语音控制，可说：放大 / 缩小 / 左转 / 平面图 / 选择证物…';
      }
    });
    bus.register({
      id: 'scene.voice.off', title: '关闭场景语音控制', group: '场景3D',
      aliases: ['关闭语音控制', '关闭现场语音', '停止现场语音控制', '关闭3d语音', '停止三维语音'],
      keywords: ['voice', '3d语音'], perm: 'scene', example: '关闭语音控制',
      run: function () {
        if (!sceneOpenNow()) return '现场 3D 当前未打开。';
        var btn = byId('s3VoiceClose');
        if (btn) { btn.click(); return '已关闭现场3D语音控制。'; }
        return { ok: false, reply: '现场3D语音面板未就绪。' };
      }
    });
    bus.register({
      id: 'scene.env', title: '环境还原', group: '场景3D',
      aliases: ['环境还原', '现场环境还原', '还原现场环境', '打开环境还原', '现场环境', '环境氛围还原'],
      keywords: ['env', '环境', '氛围', '天气'], perm: 'scene', example: '环境还原',
      run: function () {
        var api = ensureScene();
        if (!api) return { ok: false, reply: '现场3D模块未加载。' };
        if (!clickId('s3EnvBtn')) return { ok: false, reply: '环境还原入口未就绪。' };
        return '已打开环境还原面板，可设置案发时间 / 环境 / 天气 / 光照后点“应用氛围”。';
      }
    });
    bus.register({
      id: 'scene.persona', title: '嫌疑人再现', group: '场景3D',
      aliases: ['嫌疑人再现', '打开嫌疑人再现', '模拟嫌疑人', '嫌疑人投射', '嫌疑人放到现场', '嫌疑人再现面板'],
      keywords: ['persona', '嫌疑人', '投射'], perm: 'scene', example: '嫌疑人再现',
      run: function () {
        var api = ensureScene();
        if (!api) return { ok: false, reply: '现场3D模块未加载。' };
        if (!clickId('s3PersonaBtn')) return { ok: false, reply: '嫌疑人再现入口未就绪。' };
        return '已打开嫌疑人再现面板，可上传参考照或摄像头拍摄后放入现场。';
      }
    });
    bus.register({
      id: 'scene.measure', title: '量测模式', group: '场景3D',
      aliases: ['量测', '量测模式', '打开量测', '空间量测', '测量模式', '量测工具'],
      keywords: ['measure', '测量'], perm: 'scene', example: '量测模式',
      run: function () {
        var api = ensureScene();
        if (!api) return { ok: false, reply: '现场3D模块未加载。' };
        var panel = byId('s3MeasurePanel');
        if (!panel) return { ok: false, reply: '量测面板未就绪（请先刷新/重新打开界面）。' };
        if (!panel.classList.contains('show')) clickId('s3MeasureBtn');
        return '已打开空间量测面板，可选择距离 / 面积 / 角度 / 高度后在模型上点选。';
      }
    });
    function addMeasure(id, mode, title, aliases, label, need) {
      bus.register({
        id: id, title: title, group: '场景3D', aliases: aliases,
        keywords: ['measure', '量测', mode], perm: 'scene', example: title,
        run: function () {
          var api = ensureScene();
          if (!api || !api.measure || typeof api.measure.setMode !== 'function') return { ok: false, reply: '量测接口未就绪。' };
          var panel = byId('s3MeasurePanel');
          if (panel && !panel.classList.contains('show')) clickId('s3MeasureBtn');
          var okSet = api.measure.setMode(mode);
          if (okSet === false) return { ok: false, reply: '量测模式设置失败。' };
          return '已切换到' + label + '量测：' + need + '，请在模型上轻点选点。';
        }
      });
    }
    addMeasure('scene.measure.distance', 'distance', '距离量测', ['距离量测', '测量距离', '量距离', '测距', '量测距离', '距离测量'], '距离', '需 2 点');
    addMeasure('scene.measure.area', 'area', '面积量测', ['面积量测', '测量面积', '量面积', '测面积', '面积测量'], '面积', '需 ≥3 点后点「完成(闭合)」');
    addMeasure('scene.measure.angle', 'angle', '角度量测', ['角度量测', '测量角度', '量角度', '测角度', '角度测量'], '角度', '需 3 点（第 2 点为顶点）');
    addMeasure('scene.measure.height', 'height', '高度量测', ['高度量测', '测量高度', '量高度', '测高度', '高度测量'], '高度', '需 2 点');
    bus.register({
      id: 'scene.align', title: '多模型对齐', group: '场景3D',
      aliases: ['多模型对齐', '模型对齐', '对齐模型', '配准模型', '打开对齐', '多模型配准'],
      keywords: ['align', '对齐', '配准'], perm: 'scene', example: '多模型对齐',
      run: function () {
        var api = ensureScene();
        if (!api) return { ok: false, reply: '现场3D模块未加载。' };
        var panel = byId('s3AlignPanel');
        if (!panel) return { ok: false, reply: '多模型对齐面板未就绪。' };
        if (!panel.classList.contains('show')) clickId('s3AlignBtn');
        return '已打开多模型对齐面板，可加载附加模型并自动配准（PCA）后微调保存。';
      }
    });
    bus.register({
      id: 'scene.section', title: '剖面与正射', group: '场景3D',
      aliases: ['剖面', '剖面图', '剖面正射', '剖面/正射', '剖切', '剖切平面', '正射', '正射图', '打开剖面', '剖面与正射'],
      keywords: ['section', '剖面', 'ortho', '正射'], perm: 'scene', example: '剖面/正射',
      run: function () {
        var api = ensureScene();
        if (!api) return { ok: false, reply: '现场3D模块未加载。' };
        var panel = byId('s3SectionPanel');
        if (!panel) return { ok: false, reply: '剖面/正射面板未就绪。' };
        if (!panel.classList.contains('show')) clickId('s3SectionBtn');
        return '已打开剖面/正射面板，可开启剖切并导出正射顶视图 PNG。';
      }
    });
    bus.register({
      id: 'scene.export.view', title: '导出视图', group: '场景3D',
      aliases: ['导出视图', '导出当前视图', '保存视图', '视图截图', '导出3d视图', '导出现场视图'],
      keywords: ['export', 'png', '导出', '截图'], perm: 'scene', example: '导出视图',
      run: function () {
        var api = sceneApi();
        if (!api || !api.view || typeof api.view.exportPNG !== 'function') return { ok: false, reply: '导出接口未就绪。' };
        if (!sceneOpenNow()) return { ok: false, reply: '请先进入现场3D并加载模型，再导出视图。' };
        api.view.exportPNG();
        return '已触发导出当前 3D 视图 PNG（含标注 POI 与量测结果）。';
      }
    });
    bus.register({
      id: 'scene.export.ortho', title: '导出正射 PNG', group: '场景3D',
      aliases: ['导出正射', '导出正射图', '正射导出', '导出正射png', '导出正射顶视图', '正射顶视图导出'],
      keywords: ['export', 'ortho', 'png', '正射'], perm: 'scene', example: '导出正射 PNG',
      run: function () {
        var api = sceneApi();
        if (!api || !api.view || typeof api.view.orthoTop !== 'function') return { ok: false, reply: '导出接口未就绪。' };
        if (!sceneOpenNow()) return { ok: false, reply: '请先进入现场3D并加载模型，再导出正射图。' };
        api.view.orthoTop();
        return '已触发导出正射顶视图 PNG。';
      }
    });

    /* ---- 设置 ---- */
    bus.register({
      id: 'settings.open', title: '打开设置', group: '设置',
      aliases: ['设置', '打开设置', '设置面板', '配置', '偏好', '打开设置面板', '设置中心', '设置页', '系统设置'],
      keywords: ['settings', '配置', 'ai引擎'], perm: 'settings', example: '打开设置',
      run: function () {
        openSettingsGroup('setGroupCommon');
        return '已打开设置面板（常用分组）。';
      }
    });
    bus.register({
      id: 'settings.close', title: '关闭设置', group: '设置',
      aliases: ['关闭设置', '退出设置', '关闭设置面板', '关闭配置', '关闭偏好', '退出设置面板'],
      keywords: ['settings', '关闭'], perm: 'settings', example: '关闭设置',
      run: function () {
        var l = byId('settingsLayer');
        if (!l || !l.classList.contains('show')) return '设置面板当前未打开。';
        l.classList.remove('show');
        return '已关闭设置面板。';
      }
    });
    bus.register({
      id: 'settings.ai', title: '打开 AI 设置', group: '设置',
      aliases: ['ai设置', '打开ai设置', '模型设置', '大模型设置', 'deepseek设置', '打开deepseek设置', 'api设置', '引擎设置', 'ai引擎设置', '文字设置', '打开模型设置', '文字模型设置'],
      keywords: ['deepseek', 'api', '模型', 'ai'], perm: 'settings', example: '打开 AI 设置',
      run: function () {
        openSettingsGroup('setGroupAi');
        return '已打开 AI 设置（DeepSeek 分组已展开）。';
      }
    });
    bus.register({
      id: 'settings.voice', title: '打开语音与音色设置', group: '设置',
      aliases: ['语音设置', '打开语音设置', '音色设置', '打开音色设置', 'tts设置', '声音设置', '豆包设置', '语音与音色设置', '打开语音与音色设置'],
      keywords: ['tts', 'asr', '音色', '豆包'], perm: 'settings', example: '打开语音设置',
      run: function () {
        openSettingsGroup('setGroupCommon');
        return '已打开豆包语音设置（语音分组已展开）。';
      }
    });
    bus.register({
      id: 'settings.vision', title: '打开视觉与人脸设置', group: '设置',
      aliases: ['视觉设置', '打开视觉设置', '人脸设置', '打开人脸设置', '视觉与人脸', '视觉和人脸设置', 'face设置'],
      keywords: ['vision', 'face', '视觉', '人脸'], perm: 'settings', example: '打开视觉设置',
      run: function () {
        openSettingsGroup('setGroupAi');
        return '已打开 DeepSeek 设置（视觉与人脸已复用 DeepSeek 配置）。';
      }
    });
    bus.register({
      id: 'settings.advanced', title: '打开高级设置', group: '设置',
      aliases: ['高级设置', '打开高级设置', '三维重建设置', '重建设置', '3dgs设置', '重建服务设置', '其他设置', '高级选项'],
      keywords: ['recon', '3dgs', '重建', '高级'], perm: 'settings', example: '打开高级设置',
      run: function () {
        openSettingsGroup('setGroupAi');
        return '已打开 DeepSeek 设置（视觉 / 人脸 / 重建统一复用）。';
      }
    });
    bus.register({
      id: 'settings.save', title: '保存设置', group: '设置',
      aliases: ['保存设置', '保存并生效', '保存配置', '保存全部', '保存设置并生效', '保存ai设置'],
      keywords: ['save', '保存'], perm: 'settings', example: '保存设置',
      confirmText: '将把当前设置写入本机并立即生效',
      run: async function () {
        if (typeof saveSettings !== 'function') return { ok: false, reply: '设置保存函数不可用。' };
        const saved = await saveSettings();
        if (saved === false) return { ok: false, reply: '设置保存失败，请检查本机后端连接。' };
        return '设置已保存并生效。';
      }
    });

    /* ---- 交互 ---- */
    bus.register({
      id: 'interact.voice.listen.on', title: '开启语音监听', group: '交互',
      aliases: ['开启语音监听', '打开语音监听', '语音监听', '开启监听', '持续监听', '开始语音监听', '打开持续监听', '开启麦克风监听'],
      keywords: ['vad', 'mic', '监听', '麦克风'], perm: 'operate', example: '开启语音监听',
      run: async function () {
        if (isCActive()) return { ok: false, reply: '实时通话进行中，请先结束通话。' };
        if (isVActive()) return '语音持续监听已在运行。';
        if (typeof vStart !== 'function') return { ok: false, reply: '语音模块未加载。' };
        try { await vStart(); } catch (e) {}
        return isVActive() ? '已开启语音持续监听，直接说话即可。' : { ok: false, reply: '未能开启语音监听（请检查麦克风权限或后端）。' };
      }
    });
    bus.register({
      id: 'interact.voice.listen.off', title: '关闭语音监听', group: '交互',
      aliases: ['关闭语音监听', '停止监听', '关闭监听', '停止语音监听', '关闭持续监听', '关闭麦克风监听'],
      keywords: ['vad', 'mic', '监听'], perm: 'operate', example: '关闭语音监听',
      run: function () {
        if (!isVActive()) return '语音监听当前未开启。';
        if (typeof vStop !== 'function') return { ok: false, reply: '语音模块未加载。' };
        vStop();
        return '已关闭语音监听。';
      }
    });
    bus.register({
      id: 'interact.call.start', title: '开始全双工通话', group: '交互',
      aliases: ['开始全双工通话', '开始通话', '开启通话', '实时通话', '全双工通话', '打电话', '开始实时通话', '语音通话', '呼叫'],
      keywords: ['call', '通话', '实时'], perm: 'operate', example: '开始全双工通话',
      run: async function () {
        if (isCActive()) return '实时通话已在进行中。';
        if (!isLogged()) return { ok: false, reply: '请先登录后再发起实时通话。' };
        if (typeof cStart !== 'function') return { ok: false, reply: '通话模块未加载。' };
        try { await cStart(); } catch (e) {}
        return isCActive() ? '已开始全双工实时通话，直接说话即可。' : { ok: false, reply: '实时通话启动失败（请检查麦克风或后端）。' };
      }
    });
    bus.register({
      id: 'interact.call.stop', title: '停止全双工通话', group: '交互',
      aliases: ['停止全双工通话', '停止通话', '结束通话', '挂断', '挂断电话', '停止实时通话', '关闭通话', '结束实时通话', '结束全双工通话'],
      keywords: ['call', '挂断', '通话'], perm: 'operate', example: '停止全双工通话',
      run: function () {
        if (!isCActive()) return '当前不在实时通话中。';
        if (typeof cTeardown !== 'function') return { ok: false, reply: '通话模块未加载。' };
        cTeardown();
        return '已结束实时通话。';
      }
    });
    bus.register({
      id: 'ui.palette', title: '打开命令面板', group: '交互',
      aliases: ['命令面板', '打开命令面板', '指令面板', '搜索指令', '命令搜索', '打开指令面板', 'cmd面板', 'palette'],
      keywords: ['command', 'ctrl+k', 'cmd'],
      perm: 'navigate', example: '打开命令面板',
      run: function () {
        if (typeof document === 'undefined') return { ok: false, reply: '命令面板仅在桌面界面可用。' };
        openPalette();
        return '已打开命令面板（Ctrl+K 可随时唤起）。';
      }
    });

    /* ---- 案件 / 证据快捷 ---- */
    bus.register({
      id: 'case.audit.verify', title: '校验审计链', group: '案件与证据',
      aliases: ['校验审计链', '验证审计链', '刷新审计链', '审计链校验', '校验哈希链', '审计校验', '验证审计', '审计链验证'],
      keywords: ['audit', 'sha256', '哈希链'], perm: 'operate', example: '校验审计链',
      run: async function () {
        if (typeof xzVerifyAudit !== 'function') return { ok: false, reply: '审计校验函数不可用。' };
        var r = await xzVerifyAudit();
        if (r && r.ok) return '审计链校验通过：' + (r.raw || 'OK');
        return { ok: false, reply: '审计链校验失败：' + ((r && r.raw) || '后端未返回结果') };
      }
    });
    bus.register({
      id: 'eval.run', title: '运行黄金集评测', group: '案件与证据',
      aliases: ['运行黄金集评测', '黄金集评测', '运行评测', '开始评测', '评测回放', '黄金集回归', '运行黄金集'],
      keywords: ['eval', 'golden', '评测'], perm: 'operate', example: '运行黄金集评测',
      run: async function () {
        if (typeof xevalRun !== 'function') return { ok: false, reply: '评测模块未加载。' };
        navTo('编排');
        await delay(120);
        await xevalRun();
        var upd = byId('agentEvalUpdated');
        var t = upd && upd.textContent ? ('（' + upd.textContent + '）') : '';
        return '黄金集评测已运行' + t + '，结果见「编排 → 评测回放平台」。';
      }
    });
    bus.register({
      id: 'case.new', title: '新建案件', group: '案件与证据',
      aliases: ['新建案件', '创建案件', '添加案件', '登记案件', '新案件', '新增案件'],
      keywords: ['case', 'create', '新建'], perm: 'operate', example: '新建案件',
      run: async function () {
        if (typeof xopenCreateForm !== 'function') return { ok: false, reply: '工作区表单未就绪。' };
        navTo('案件');
        await delay(60);
        await xopenCreateForm();
        var fl = byId('formLayer');
        if (fl && fl.classList.contains('show')) return '已打开新建案件表单，请填写后提交。';
        return { ok: false, reply: '无法打开新建案件表单（请确认已登录并在案件模块）。' };
      }
    });
    bus.register({
      id: 'evidence.new', title: '新建证据', group: '案件与证据',
      aliases: ['新建证据', '添加证据', '新增证据', '登记证据', '新证据'],
      keywords: ['evidence', 'create', '新建'], perm: 'operate', example: '新建证据',
      run: async function () {
        if (typeof xopenCreateForm !== 'function') return { ok: false, reply: '工作区表单未就绪。' };
        navTo('证据');
        await delay(60);
        await xopenCreateForm();
        var fl = byId('formLayer');
        if (fl && fl.classList.contains('show')) return '已打开添加证据表单，请填写后提交。';
        return { ok: false, reply: '无法打开添加证据表单（请确认已登录并在证据模块）。' };
      }
    });
    function exportCmd(kind, id, title, aliases, label) {
      bus.register({
        id: id, title: title, group: '案件与证据', aliases: aliases,
        keywords: ['export', kind, '导出', label], perm: 'operate', example: title,
        run: function () {
          var detail = byId('detailLayer');
          if (!detail || !detail.classList.contains('show')) {
            return { ok: false, reply: '请先打开案件详情，再说“' + title + '”。' };
          }
          try {
            if (typeof window !== 'undefined' && window.XZCaseDetailV2 && typeof window.XZCaseDetailV2.ensureSelector === 'function') {
              window.XZCaseDetailV2.ensureSelector('button[data-cmp="' + kind + '"]');
            }
          } catch (eEnsure2) {}
          var btn = detail.querySelector('button[data-cmp="' + kind + '"]');
          if (!btn) return { ok: false, reply: '当前详情面板没有合规导出按钮（' + label + '）；请打开案件详情后再试。' };
          try { btn.click(); } catch (e) { return { ok: false, reply: '触发导出按钮失败：' + (e && e.message ? e.message : e) }; }
          return '已触发导出案件 ' + label + '，导出结果会显示在详情面板合规导出区。';
        }
      });
    }
    exportCmd('pdf', 'case.export.pdf', '导出案件 PDF', ['导出案件pdf', '导出pdf', '导出案件pdf/a', '导出pdf/a', '导出案件为pdf', '案件导出pdf', '导出当前案件pdf'], 'PDF/A');
    exportCmd('ofd', 'case.export.ofd', '导出案件 OFD', ['导出案件ofd', '导出ofd', '导出案件为ofd', '案件导出ofd', '导出当前案件ofd', '导出卷宗ofd'], 'OFD');

    /* ---- 交互权限开关（permToggle：权限开关指令自身不受 scope 限制，便于随时启停） ---- */
    bus.register({
      id: 'perm.voice.settings.on', title: '开启语音修改设置权限', group: '权限',
      aliases: ['开启语音设置权限', '打开语音设置权限', '允许语音修改设置', '语音修改设置权限', '开启语音修改设置权限', '语音设置权限开启'],
      keywords: ['voice', 'voice:settings', '权限'], perm: 'settings', permToggle: true, example: '开启语音修改设置权限',
      run: function () { perm.set('voice', 'settings', true); return '已开启语音修改设置权限。'; }
    });
    bus.register({
      id: 'perm.voice.settings.off', title: '关闭语音修改设置权限', group: '权限',
      aliases: ['关闭语音设置权限', '取消语音设置权限', '禁止语音修改设置', '关闭语音修改设置权限', '语音设置权限关闭'],
      keywords: ['voice', 'voice:settings', '权限'], perm: 'settings', permToggle: true, example: '关闭语音修改设置权限',
      run: function () { perm.set('voice', 'settings', false); return '已关闭语音修改设置权限。'; }
    });
    bus.register({
      id: 'perm.gesture.on', title: '开启手势控制权限', group: '权限',
      aliases: ['开启手势控制权限', '打开手势控制权限', '允许手势指令', '开启手势指令权限', '手势控制权限开启', '打开手势权限', '手势控制权限'],
      keywords: ['gesture', '手势', '权限'], perm: 'settings', permToggle: true, example: '开启手势控制权限',
      run: function () {
        perm.master('gesture', true);
        return '已开启手势控制权限（导航/操作开启，修改设置默认关闭）。';
      }
    });
    bus.register({
      id: 'perm.gesture.off', title: '关闭手势控制权限', group: '权限',
      aliases: ['关闭手势控制权限', '关闭手势指令权限', '禁用手势指令', '关掉手势控制权限', '手势控制权限关闭', '禁用手势控制'],
      keywords: ['gesture', '手势', '权限'], perm: 'settings', permToggle: true, example: '关闭手势控制权限',
      run: function () { perm.master('gesture', false); return '已关闭手势控制权限（手势仍可旋转浏览，但不会触发指令）。'; }
    });
    bus.register({
      id: 'perm.text.on', title: '开启文字指令权限', group: '权限',
      aliases: ['开启文字指令权限', '打开文字指令权限', '允许文字指令', '文字指令权限', '开启文字设置权限', '文字指令权限开启'],
      keywords: ['text', '文字', '权限'], perm: 'settings', permToggle: true, example: '开启文字指令权限',
      run: function () {
        perm.master('text', true);
        return '已开启文字指令权限（导航/修改设置/案件操作全部开启）。';
      }
    });
    bus.register({
      id: 'perm.text.off', title: '关闭文字指令权限', group: '权限',
      aliases: ['关闭文字指令权限', '关闭文字设置权限', '禁用文字指令', '文字指令权限关闭', '关掉文字指令权限'],
      keywords: ['text', '文字', '权限'], perm: 'settings', permToggle: true, example: '关闭文字指令权限',
      run: function () { perm.master('text', false); return '已关闭文字指令权限。'; }
    });
  }

  /* ---------------- 实例化 ---------------- */
  var browserStorage = IS_BROWSER ? pickStorage(root.localStorage) : fallbackStore;
  if (IS_BROWSER) {
    XZPerm = createPerm({ storage: browserStorage, onChange: handlePermChange });
  } else {
    XZPerm = createPerm({ storage: fallbackStore });
  }
  XZCmd = createBus({ perm: XZPerm, storage: IS_BROWSER ? browserStorage : fallbackStore });
  registerAllCommands(XZCmd, XZPerm);

  if (IS_BROWSER) {
    root.XZPerm = XZPerm;
    root.XZCmd = XZCmd;
    /* 语音/文字统一语义入口：所有输入（豆包全双工语音、聊天框文字、现场3D输入框、手势描述）
     * 都调用同一个函数，能力完全一致，不区分来源：
     *   ① XZCmd.resolve：结构化指令总线（后端 intent.resolve 语义判定 + 权限 + 确认 + 本地兜底）
     *   ② 未命中 → 后端 DeepSeek 对话（AiTurnWithUi：全部工具 + 实时界面上下文 __xzUiContext） */
    root.xzSemanticAsk = async function (text, source) {
      var raw = String(text == null ? '' : text).trim();
      var src = (source === 'voice' || source === 'gesture') ? source : 'text';
      if (!raw) return { handled: false, reply: '', via: '' };
      var routed = null;
      try { routed = await XZCmd.resolve(raw, src); } catch (e) { routed = null; }
      if (routed && routed.handled) {
        return {
          handled: true, executed: !!routed.executed, needConfirm: !!routed.needConfirm,
          reply: routed.reply || (routed.executed ? '已执行。' : '已处理。'), via: 'resolve'
        };
      }
      /* 未命中结构化指令：语音与文字一律走同一套带全部工具的对话（含户型/匹配/界面操控/动态还原等） */
      var ctx = '';
      try { ctx = (typeof root.__xzUiContext === 'function') ? String(root.__xzUiContext() || '') : ''; } catch (e2) { ctx = ''; }
      var reply = '';
      var b = null;
      try { if (typeof bridge !== 'undefined' && bridge && typeof bridge.call === 'function') b = bridge; } catch (e3) {}
      if (!b) { try { if (root.bridge && typeof root.bridge.call === 'function') b = root.bridge; } catch (e4) {} }
      if (b) {
        try {
          var cr = await b.call('chat', raw, ctx);
          reply = (typeof cr === 'string') ? cr.trim() : String(cr || '');
          if (reply.indexOf('ERR:') === 0) reply = '';
        } catch (e5) { reply = ''; }
      }
      if (!reply && routed && routed.reply) reply = String(routed.reply).trim();
      return { handled: false, reply: reply, via: reply ? 'chat' : '' };
    };
    XZCmd.openPalette = openPalette;
    XZCmd.closePalette = closePalette;
    XZCmd.togglePalette = function () { if (paletteOpen) closePalette(); else openPalette(); };
    XZCmd.openSettingsGroup = openSettingsGroup;
    XZCmd.applySettingsFilter = applySettingsFilter;
    XZCmd.syncPermUI = syncPermUI;
    if (document.readyState === 'loading') document.addEventListener('DOMContentLoaded', initBrowser);
    else initBrowser();
  }

  return {
    VERSION: VERSION,
    createPerm: createPerm,
    createBus: createBus,
    registerAllCommands: registerAllCommands,
    XZPerm: XZPerm,
    XZCmd: XZCmd,
    normText: normText,
    canonText: canonText,
    canonQuery: canonQuery,
    isAIQuery: isAIQuery,
    scorePair: scorePair,
    wordSeqScore: wordSeqScore,
    fuzzyScore: fuzzyScore,
    DEFAULT_PERMS: DEFAULT_PERMS,
    SCOPES: SCOPES,
    BACKEND_CATALOG_IDS: BACKEND_CATALOG_IDS,
    BACKEND_MAP: BACKEND_MAP,
    INTENT_PARAM_SCHEMAS: INTENT_PARAM_SCHEMAS,
    SETTINGS_GROUPS: SETTINGS_GROUPS,
    REMOTE_GROUP_FALLBACK: REMOTE_GROUP_FALLBACK,
    CAPS_CACHE_VERSION: CAPS_CACHE_VERSION,
    CAPS_CACHE_KEY: CAPS_CACHE_KEY,
    describeBackendCommand: describeBackendCommand,
    validateBackendParams: validateBackendParams,
    scoreRemoteCapability: scoreRemoteCapability,
    remoteGroupTitle: remoteGroupTitle,
    settingsGroupInfo: settingsGroupInfo,
    defaultRunCustom: defaultRunCustom
  };
}));
