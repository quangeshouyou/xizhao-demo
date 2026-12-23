/* 犀照 · 统一指令总线离线测试：匹配 / 别名 / 模糊 / AI 排除 / 权限 / 确认流
 * 运行：node scripts/test_command_bus.js
 */
'use strict';
const path = require('path');
const assert = require('assert');
const core = require(path.join(__dirname, '..', 'ui', 'command_bus.js'));

const { createBus, createPerm, registerAllCommands, XZCmd, XZPerm, isAIQuery, scorePair } = core;

let passed = 0;
function ok(name) { passed++; console.log('  ok - ' + name); }
function memStorage() {
  const d = {};
  return {
    getItem: (k) => (Object.prototype.hasOwnProperty.call(d, k) ? d[k] : null),
    setItem: (k, v) => { d[k] = String(v); },
    removeItem: (k) => { delete d[k]; }
  };
}

(async function main() {
  /* ---------- 1. 注册表与目录 ---------- */
  console.log('[1] registry');
  const all = XZCmd.list();
  assert(all.length >= 45, 'expected >=45 commands, got ' + all.length);
  const ids = new Set(all.map((c) => c.id));
  assert.strictEqual(ids.size, all.length, 'duplicate command ids');
  assert(XZCmd.get('scene.open') && XZCmd.get('settings.open') && XZCmd.get('ui.palette'));
  assert(XZCmd.get('interact.gesture.on') && XZCmd.get('case.audit.verify') && XZCmd.get('eval.run'));
  assert(XZCmd.get('perm.voice.settings.off') && XZCmd.get('case.export.pdf') && XZCmd.get('case.export.ofd'));
  ok('registered ' + all.length + ' unique commands');

  /* ---------- 2. 精确 / 别名 / 同义词匹配 ---------- */
  console.log('[2] matching + aliases + synonyms');
  const expectTop = [
    ['打开设置', 'settings.open'],
    ['设置', 'settings.open'],
    ['配置', 'settings.open'],
    ['打开配置', 'settings.open'],
    ['关闭设置', 'settings.close'],
    ['进入现场模拟', 'scene.open'],
    ['现场3D', 'scene.open'],
    ['现场模拟', 'scene.open'],
    ['三维现场', 'scene.open'],
    ['看现场', 'scene.open'],
    ['进入3D', 'scene.open'],
    ['回到首页', 'nav.assistant'],
    ['打开案件', 'nav.cases'],
    ['案件', 'nav.cases'],
    ['打开人员', 'nav.persons'],
    ['打开证据', 'nav.evidence'],
    ['打开期限', 'nav.deadlines'],
    ['打开财物', 'nav.properties'],
    ['打开编排', 'nav.agents'],
    ['打开会议', 'nav.meetings'],
    ['打开审计', 'nav.audit'],
    ['平面图', 'scene.plan'],
    ['自动制图', 'scene.plan'],
    ['高清画质', 'scene.quality.hd'],
    ['流畅画质', 'scene.quality.smooth'],
    ['全屏', 'scene.fullscreen.on'],
    ['打开全屏', 'scene.fullscreen.on'],
    ['退出全屏', 'scene.fullscreen.off'],
    ['切换全屏', 'scene.fullscreen.toggle'],
    ['打开AI设置', 'settings.ai'],
    ['AI设置', 'settings.ai'],
    ['打开语音设置', 'settings.voice'],
    ['音色设置', 'settings.voice'],
    ['视觉设置', 'settings.vision'],
    ['人脸设置', 'settings.vision'],
    ['高级设置', 'settings.advanced'],
    ['三维重建设置', 'settings.advanced'],
    ['保存设置', 'settings.save'],
    ['开启语音监听', 'interact.voice.listen.on'],
    ['关闭语音监听', 'interact.voice.listen.off'],
    ['开始全双工通话', 'interact.call.start'],
    ['停止全双工通话', 'interact.call.stop'],
    ['开启手势控制', 'interact.gesture.on'],
    ['关闭手势控制', 'interact.gesture.off'],
    ['校验审计链', 'case.audit.verify'],
    ['刷新审计链', 'case.audit.verify'],
    ['运行黄金集评测', 'eval.run'],
    ['新建案件', 'case.new'],
    ['添加证据', 'evidence.new'],
    ['导出案件PDF', 'case.export.pdf'],
    ['导出案件OFD', 'case.export.ofd'],
    ['量距离', 'scene.measure.distance'],
    ['面积量测', 'scene.measure.area'],
    ['角度量测', 'scene.measure.angle'],
    ['高度量测', 'scene.measure.height'],
    ['多模型对齐', 'scene.align'],
    ['剖面', 'scene.section'],
    ['导出正射PNG', 'scene.export.ortho'],
    ['导出视图', 'scene.export.view'],
    ['环境还原', 'scene.env'],
    ['嫌疑人再现', 'scene.persona'],
    ['开启语音修改设置权限', 'perm.voice.settings.on'],
    ['关闭语音设置权限', 'perm.voice.settings.off'],
    ['开启手势控制权限', 'perm.gesture.on'],
    ['关闭手势控制权限', 'perm.gesture.off'],
    ['关闭文字指令权限', 'perm.text.off'],
    ['打开命令面板', 'ui.palette']
  ];
  for (const [q, id] of expectTop) {
    const m = XZCmd.match(q);
    assert(m, 'should match: ' + q);
    assert.strictEqual(m.commandId, id, 'query "' + q + '" expected ' + id + ', got ' + m.commandId + ' (' + m.score + ')');
  }
  ok('all ' + expectTop.length + ' canonical/alias/synonym queries resolve to expected command');
  // 口语/礼貌前缀
  assert.strictEqual(XZCmd.match('帮我打开设置').commandId, 'settings.open');
  assert.strictEqual(XZCmd.match('请帮我进入现场3D').commandId, 'scene.open');
  ok('polite prefix ("帮我/请帮我") handled');

  /* ---------- 3. 打分层级：精确 > 前缀 > 子串 > 模糊 ---------- */
  console.log('[3] scoring hierarchy');
  const sExact = scorePair('打开设置', '打开设置');
  const sPrefix = scorePair('打开设置', '打开设置面板');
  const sSub = scorePair('设置', '打开设置');
  const sFuzzy = scorePair('打设置', '打开设置');
  assert(sExact > sPrefix, 'exact > prefix');
  assert(sPrefix > sSub, 'prefix > substring');
  assert(sSub > sFuzzy, 'substring > fuzzy');
  assert(sFuzzy > 0, 'fuzzy score positive');
  ok('exact ' + sExact + ' > prefix ' + sPrefix + ' > substring ' + sSub.toFixed(1) + ' > fuzzy ' + sFuzzy.toFixed(1));
  // 搜索返回按分数排序且带分组
  const r = XZCmd.search('设置');
  assert(r.length > 1 && r[0].id === 'settings.open' && r[0].score === 100);
  assert(r.every((x, i) => i === 0 || r[i - 1].score >= x.score), 'search sorted desc');
  assert(XZCmd.search('打开设置面板').some((x) => x.id === 'settings.open'));
  // 低分不路由
  assert.strictEqual(XZCmd.match('设置一下').commandId, 'settings.open'); // 口语助词可剥离
  assert.strictEqual(XZCmd.match('把那个东西弄一下'), null);
  ok('search sorted + low-confidence text not routed');

  /* ---------- 4. AI 问题排除（不误拦） ---------- */
  console.log('[4] AI query exclusion');
  const aiQueries = [
    '帮我分析案件', '查超期期限', '案件概要', '查看超期期限', '帮我分析最新案件',
    '运行受立案 Agent', '这是什么部位', '案件进展如何', '最近有哪些超期期限？',
    '帮我总结一下证据', '为什么这个案件超期了', '查一下涉案财物'
  ];
  for (const q of aiQueries) {
    assert.strictEqual(isAIQuery(q), true, 'expected AI guard: ' + q);
    assert.strictEqual(XZCmd.match(q), null, 'must not route AI query: ' + q);
  }
  ok(aiQueries.length + ' AI-style queries excluded');
  // 未匹配的普通文本也不处理
  const unhandled = [];
  for (const q of ['今天天气不错', '打开我的世界', '给嫌疑人做心理画像']) {
    const m = XZCmd.match(q);
    if (m) unhandled.push(q + '->' + m.commandId);
  }
  assert.deepStrictEqual(unhandled, [], 'unexpected route: ' + unhandled.join(','));
  ok('non-command texts not routed');

  /* ---------- 5. 权限默认值与校验 ---------- */
  console.log('[5] permissions');
  const pStore = memStorage();
  const perm = createPerm({ storage: pStore });
  assert.deepStrictEqual(perm.describe(), {
    voice: { navigate: true, settings: true, operate: true },
    text: { navigate: true, settings: true, operate: true },
    gesture: { navigate: true, settings: false, operate: true }
  });
  ok('defaults: voice/text all on; gesture navigate/operate on, settings off');
  const settingsCmd = { id: 't.settings', title: '测试设置指令', perm: 'settings' };
  const sceneCmd = { id: 't.scene', title: '测试场景指令', perm: 'scene' };
  const navCmd = { id: 't.nav', title: '测试导航指令', perm: 'navigate' };
  assert.strictEqual(perm.get('gesture', 'settings'), false);
  assert.strictEqual(perm.check('gesture', settingsCmd).ok, false);
  assert(/未开启「修改设置」权限/.test(perm.check('gesture', settingsCmd).reason));
  assert.strictEqual(perm.check('voice', settingsCmd).ok, true);
  assert.strictEqual(perm.check('gesture', sceneCmd).ok, true);   // scene -> operate
  assert.strictEqual(perm.check('gesture', navCmd).ok, true);
  ok('gesture + settings denied; voice + settings allowed; scene mapped to operate');

  // 持久化（同一 perm 实例 + 同一 storage）
  const permA = perm;
  const busA = createBus({ perm: permA, storage: pStore });
  let ran = 0;
  busA.register({ id: 't.set', title: '测试设置', group: '测试', perm: 'settings', run: () => { ran++; return 'done'; } });
  busA.register({ id: 't.perm', title: '测试权限开关', group: '测试', perm: 'settings', permToggle: true, run: () => 'toggled' });
  let res = await busA.exec('t.set', { source: 'gesture' });
  assert.strictEqual(res.ok, false); assert.strictEqual(res.denied, true); assert.strictEqual(res.executed, false);
  assert.strictEqual(ran, 0, 'denied command must not execute');
  assert(/手势/.test(res.reply) && /权限/.test(res.reply));
  ok('gesture executing settings command denied with guidance, run not invoked');
  res = await busA.exec('t.perm', { source: 'gesture' });
  assert.strictEqual(res.ok, true); assert.strictEqual(res.executed, true);
  ok('permToggle commands exempt (can re-enable permissions)');
  permA.set('gesture', 'settings', true);
  res = await busA.exec('t.set', { source: 'gesture' });
  assert.strictEqual(res.ok, true); assert.strictEqual(ran, 1);
  assert.strictEqual(JSON.parse(pStore.getItem('xz_perm_v1')).gesture.settings, true);
  ok('set persists to xz_perm_v1 and allows after grant');
  // master 开关
  permA.master('gesture', false);
  assert.strictEqual(permA.isMaster('gesture'), false);
  assert.strictEqual(permA.get('gesture', 'navigate'), false);
  assert.strictEqual(permA.check('gesture', navCmd).ok, false);
  permA.master('gesture', true);
  assert.strictEqual(permA.isMaster('gesture'), true);
  assert.strictEqual(permA.get('gesture', 'navigate'), true);
  assert.strictEqual(permA.get('gesture', 'settings'), false);
  ok('master off disables all scopes; master on restores source defaults');

  /* ---------- 6. 确认流（needConfirm / 确认 / 取消 / 清理） ---------- */
  console.log('[6] confirm flow');
  const cStore = memStorage();
  const bus = createBus({ perm: createPerm({ storage: cStore }), storage: cStore });
  let count = 0;
  const events = [];
  bus.register({
    id: 't.confirm', title: '测试确认指令', group: '测试', perm: 'operate',
    aliases: ['测试确认指令'], confirmText: '将修改本机配置',
    run: () => { count++; events.push('ran'); return '已执行确认指令'; }
  });
  bus.register({ id: 't.plain', title: '测试普通指令', group: '测试', perm: 'operate', aliases: ['测试普通指令'], run: () => 'ok' });

  let r1 = await bus.route('测试确认指令', 'text');
  assert.strictEqual(r1.handled, true);
  assert.strictEqual(r1.needConfirm, true);
  assert.strictEqual(r1.executed, false);
  assert.strictEqual(count, 0);
  assert(bus.getPending() && bus.getPending().cmdId === 't.confirm');
  ok('needConfirm returned, run deferred, pending stored');

  let r2 = await bus.route('确认', 'text');
  assert.strictEqual(r2.handled, true);
  assert.strictEqual(r2.executed, true);
  assert.strictEqual(count, 1);
  assert.strictEqual(bus.getPending(), null);
  assert(/已执行确认指令/.test(r2.reply));
  ok('“确认” executes pending command and clears pending');

  // 取消
  r1 = await bus.route('测试确认指令', 'voice');
  assert.strictEqual(r1.needConfirm, true);
  r2 = await bus.route('取消', 'voice');
  assert.strictEqual(r2.handled, true);
  assert.strictEqual(r2.executed, false);
  assert.strictEqual(count, 1);
  assert.strictEqual(bus.getPending(), null);
  assert(/取消/.test(r2.reply));
  ok('“取消” discards pending without executing');

  // 好/确定 也算确认
  await bus.route('测试确认指令', 'text');
  r2 = await bus.route('好的', 'text');
  assert.strictEqual(r2.executed, true);
  assert.strictEqual(count, 2);
  ok('“好的” also confirms');

  // 待确认状态下说其他指令：清除旧 pending 并正常路由新指令
  r1 = await bus.route('测试确认指令', 'text');
  assert(bus.getPending());
  r2 = await bus.route('测试普通指令', 'text');
  assert.strictEqual(r2.handled, true);
  assert.strictEqual(r2.commandId, 't.plain');
  assert.strictEqual(r2.executed, true);
  assert.strictEqual(bus.getPending(), null);
  assert.strictEqual(count, 2);
  ok('other command clears stale pending and routes normally');

  // 过期 pending 自动失效
  const busExp = createBus({ perm: createPerm({ storage: memStorage() }), storage: memStorage(), pendingTtl: 5 });
  let expCount = 0;
  busExp.register({ id: 't.exp', title: '过期指令', group: '测试', perm: 'operate', confirmText: '确认?', run: () => { expCount++; return 'ok'; } });
  await busExp.route('过期指令', 'text');
  assert(busExp.getPending());
  await new Promise((r) => setTimeout(r, 15));
  const re = await busExp.route('确认', 'text');
  assert.strictEqual(re.handled, false);
  assert.strictEqual(busExp.getPending(), null);
  assert.strictEqual(expCount, 0);
  ok('expired pending cleared and confirm ignored');

  /* ---------- 7. 真实注册表的基础路由（默认内存态） ---------- */
  console.log('[7] default registry route/exec');
  const before = XZPerm.get('voice', 'settings');
  let rr = await XZCmd.route('关闭语音设置权限', 'voice');
  assert.strictEqual(rr.handled, true);
  assert.strictEqual(rr.commandId, 'perm.voice.settings.off');
  assert.strictEqual(rr.executed, true);
  assert.strictEqual(XZPerm.get('voice', 'settings'), false);
  XZPerm.set('voice', 'settings', true);
  assert.strictEqual(XZPerm.get('voice', 'settings'), before);
  // 保存设置属于修改设置类指令：路由返回 needConfirm，取消后不改任何状态
  const sr1 = await XZCmd.route('保存设置', 'text');
  assert.strictEqual(sr1.handled, true);
  assert.strictEqual(sr1.needConfirm, true);
  assert.strictEqual(sr1.executed, false);
  assert(/确认/.test(sr1.reply));
  const sr2 = await XZCmd.route('取消', 'text');
  assert.strictEqual(sr2.handled, true);
  assert.strictEqual(sr2.executed, false);
  assert.strictEqual(XZCmd.getPending(), null);
  ok('voice permission off applies immediately + XZPerm; settings.save needs confirm (cancel works)');
  // 默认 gesture settings 关闭：设置类指令被拒
  const gres = await XZCmd.exec('settings.open', { source: 'gesture' });
  assert.strictEqual(gres.ok, false);
  assert.strictEqual(gres.denied, true);
  assert(/未开启「修改设置」权限/.test(gres.reply));
  ok('default XZCmd: gesture cannot open settings (scope denied)');
  // 路由返回结构
  const routeRes = await XZCmd.route('帮我分析案件', 'text');
  assert.strictEqual(routeRes.handled, false);
  const navRes = await XZCmd.route('打开案件', 'text');
  assert.strictEqual(navRes.handled, true);
  assert.strictEqual(navRes.commandId, 'nav.cases');
  ok('route() shape: handled/commandId/reply present; AI text unhandled');

  /* ---------- 8. 后端能力映射表覆盖 ---------- */
  console.log('[8] backend mapping table');
  const {
    BACKEND_CATALOG_IDS, describeBackendCommand, validateBackendParams,
    scoreRemoteCapability, remoteGroupTitle, settingsGroupInfo
  } = core;
  assert.strictEqual(BACKEND_CATALOG_IDS.length, 40, 'expected 40 backend catalog commands');
  const localIds = new Set(XZCmd.list().map((c) => c.id));
  const sampleParams = {
    'settings.open': { group: 'deepseek' },
    'scene3d.fullscreen': { on: true },
    'scene3d.quality': { mode: 'splat' },
    'scene3d.plan': { mode: 'floor' },
    'scene3d.measure': { mode: 'distance' },
    'scene3d.gesture': { on: true },
    'scene3d.voice': { on: true },
    'voice.listen': { on: true },
    'voice.call': { on: true },
    'perm.set': { source: 'voice', scope: 'settings', value: true }
  };
  let mappedCount = 0;
  for (const id of BACKEND_CATALOG_IDS) {
    const m = describeBackendCommand(id, sampleParams[id] || {});
    assert(m && m.ok, 'backend id should map: ' + id);
    if (m.cmdId) assert(localIds.has(m.cmdId), 'mapped cmdId must exist locally: ' + id + ' -> ' + m.cmdId);
    mappedCount++;
  }
  assert.strictEqual(mappedCount, 40);
  ok('all 40 backend catalog ids mapped (cmdId exists locally or custom executor)');

  assert.strictEqual(describeBackendCommand('nav.cases', {}).cmdId, 'nav.cases');
  assert.strictEqual(describeBackendCommand('scene3d.open', {}).cmdId, 'scene.open');
  assert.strictEqual(describeBackendCommand('scene3d.close', {}).cmdId, 'scene.close');
  assert.strictEqual(describeBackendCommand('scene3d.fullscreen', { on: true }).cmdId, 'scene.fullscreen.on');
  assert.strictEqual(describeBackendCommand('scene3d.fullscreen', { on: false }).cmdId, 'scene.fullscreen.off');
  assert.strictEqual(describeBackendCommand('scene3d.quality', { mode: 'splat' }).cmdId, 'scene.quality.hd');
  assert.strictEqual(describeBackendCommand('scene3d.quality', { mode: 'point' }).cmdId, 'scene.quality.smooth');
  assert.strictEqual(describeBackendCommand('scene3d.measure', { mode: 'area' }).cmdId, 'scene.measure.area');
  assert.strictEqual(describeBackendCommand('scene3d.measure', { mode: 'height' }).cmdId, 'scene.measure.height');
  assert.strictEqual(describeBackendCommand('scene3d.gesture', { on: false }).cmdId, 'interact.gesture.off');
  assert.strictEqual(describeBackendCommand('scene3d.voice', { on: false }).cmdId, 'scene.voice.off');
  assert.strictEqual(describeBackendCommand('voice.listen', { on: false }).cmdId, 'interact.voice.listen.off');
  assert.strictEqual(describeBackendCommand('voice.call', { on: true }).cmdId, 'interact.call.start');
  assert.strictEqual(describeBackendCommand('voice.call', { on: false }).cmdId, 'interact.call.stop');
  assert.strictEqual(describeBackendCommand('settings.open', { group: 'permissions' }).custom, 'settingsOpen');
  assert.strictEqual(describeBackendCommand('perm.set', {}).custom, 'permSet');
  assert.strictEqual(describeBackendCommand('perm.set', {}).permToggle, true);
  assert.strictEqual(describeBackendCommand('export.case.pdf', {}).custom, 'caseExport');
  assert.strictEqual(describeBackendCommand('export.case.pdf', {}).exportKind, 'pdf');
  assert.strictEqual(describeBackendCommand('export.trace.pdf', {}).exportKind, 'trace_pdf');
  assert.strictEqual(describeBackendCommand('case.review.start', {}).reviewMode, 'ocr');
  assert.strictEqual(describeBackendCommand('kg.open', {}).custom, 'kgOpen');
  assert.strictEqual(describeBackendCommand('agent.proposals.open', {}).custom, 'agentProposals');
  assert.strictEqual(describeBackendCommand('scan.merge', {}).custom, 'scanMerge');
  assert.strictEqual(describeBackendCommand('no.such.cmd', {}).ok, false);
  assert.strictEqual(settingsGroupInfo('permissions').el, 'setGroupPerm');
  assert.strictEqual(settingsGroupInfo('sync').el, 'setGroupSecurity');
  assert.strictEqual(settingsGroupInfo('deepseek').el, 'setGroupAi');
  assert.strictEqual(settingsGroupInfo('recon').el, 'setGroupRecon');
  ok('mapping details: nav/scene/voice dynamic cmdId + settings groups + custom executors');

  /* ---------- 9. 后端参数校验 ---------- */
  console.log('[9] backend param validation');
  assert.strictEqual(validateBackendParams('scene3d.fullscreen', {}).ok, false);
  assert.deepStrictEqual(validateBackendParams('scene3d.fullscreen', { on: true }).value, { on: true });
  assert.strictEqual(validateBackendParams('scene3d.fullscreen', { on: 'true' }).ok, false);
  assert.deepStrictEqual(validateBackendParams('scene3d.fullscreen', { on: false, extra: 1 }).value, { on: false });
  assert.strictEqual(validateBackendParams('scene3d.measure', { mode: 'distance' }).ok, true);
  assert.strictEqual(validateBackendParams('scene3d.measure', { mode: 'volume' }).ok, false);
  assert.strictEqual(validateBackendParams('scene3d.measure', {}).ok, false);
  assert.strictEqual(validateBackendParams('perm.set', { source: 'voice', scope: 'settings', value: false }).ok, true);
  assert.strictEqual(validateBackendParams('perm.set', { source: 'voice', scope: 'settings', value: 'false' }).ok, false);
  assert.strictEqual(validateBackendParams('perm.set', { source: 'mouse', scope: 'settings', value: true }).ok, false);
  assert.strictEqual(validateBackendParams('perm.set', { source: 'voice', value: true }).ok, false);
  assert.deepStrictEqual(validateBackendParams('settings.open', {}).value, {});
  assert.deepStrictEqual(validateBackendParams('settings.open', { group: 'sync' }).value, { group: 'sync' });
  assert.strictEqual(validateBackendParams('settings.open', { group: 'nope' }).ok, false);
  assert.strictEqual(validateBackendParams('export.case.pdf', { case_id: 'c1' }).ok, true);
  assert.strictEqual(validateBackendParams('export.case.pdf', { case_id: 123 }).ok, false);
  assert.strictEqual(validateBackendParams('scan.merge', {}).ok, true);
  assert.strictEqual(validateBackendParams('nav.cases', { anything: 1 }).ok, true);
  ok('param schemas validate required/enum/type and ignore unknown fields');

  /* ---------- 10. 远端能力搜索与中文分组 ---------- */
  console.log('[10] remote capability search + groups');
  const remoteFullscreen = { id: 'scene3d.fullscreen', title: '切换全屏', description: '打开或关闭现场三维/应用的全屏显示，全屏最大化或退出全屏。', group: 'scene3d' };
  assert(scoreRemoteCapability('全屏', remoteFullscreen) > 0);
  const remoteExport = { id: 'export.case.pdf', title: '导出案件PDF', description: '导出案件文书/卷宗为 PDF 或 PDF/A 文件到导出目录。', group: 'export' };
  assert(scoreRemoteCapability('导出pdf', remoteExport) > 0);
  const remoteKg = { id: 'kg.open', title: '打开知识图谱', description: '打开案件知识图谱/关系图谱页面，查看实体关系、事实与冲突。', group: 'system' };
  assert(scoreRemoteCapability('知识图谱', remoteKg) > 0);
  const remoteNav = { id: 'nav.cases', title: '打开案件列表', description: '切换到案件管理/案件列表页面。', group: 'navigate' };
  assert.strictEqual(scoreRemoteCapability('zzzz', remoteNav), 0);
  assert.strictEqual(remoteGroupTitle('scene3d', [{ id: 'scene3d', title: '现场三维' }]), '现场三维');
  assert.strictEqual(remoteGroupTitle('scan'), '现场扫描融合');
  ok('remote scoring matches id/title/description and groups localized');

  /* ---------- 11. resolve 流程（mock 后端）与权限/确认/离线兜底 ---------- */
  console.log('[11] XZCmd.resolve flow');
  function makeResolveBus(handler, extraDeps) {
    const st = memStorage();
    const perm = createPerm({ storage: st });
    const calls = [];
    const deps = Object.assign({
      callAction: (name, args) => { calls.push({ name, args }); return handler(name, args); },
      isLogged: () => true,
      collectContext: () => ({ page: 'assistant' }),
      resolveTimeoutMs: 1000
    }, extraDeps || {});
    const bus = createBus({ perm, storage: st, resolveDeps: deps });
    registerAllCommands(bus, perm);
    return { bus, perm, calls };
  }
  function installLocalStubs(bus) {
    const counters = { nav: 0, scene: 0, save: 0, full: 0 };
    bus.register({ id: 'nav.cases', title: '打开案件', group: '导航', perm: 'navigate', run: () => { counters.nav++; return '已打开案件列表。'; } });
    bus.register({ id: 'scene.open', title: '进入现场3D', group: '场景3D', perm: 'scene', run: () => { counters.scene++; return '已进入现场 3D。'; } });
    bus.register({ id: 'settings.save', title: '保存设置', group: '设置', perm: 'settings', confirmText: '将写入设置', run: () => { counters.save++; return '设置已保存并生效。'; } });
    bus.register({ id: 'scene.fullscreen.on', title: '全屏浏览', group: '场景3D', perm: 'scene', run: () => { counters.full++; return '已进入全屏浏览。'; } });
    return counters;
  }

  // 11a LLM 解析命令 -> 顺序执行并汇总 reply
  {
    const { bus, calls } = makeResolveBus((name) => {
      assert.strictEqual(name, 'intent.resolve');
      return Promise.resolve(JSON.stringify({
        ok: true, request_id: 'ir_1', intent: 'command',
        commands: [{ commandId: 'nav.cases', params: {}, risk: 'read', requiresConfirm: false, confidence: 0.95, reason: '用户要求打开案件' }],
        reply: '好的，正在打开案件', confidence: 0.95, mode: 'llm'
      }));
    });
    const c = installLocalStubs(bus);
    const res = await bus.resolve('打开案件', 'text');
    assert.strictEqual(res.handled, true);
    assert.strictEqual(res.executed, true);
    assert.strictEqual(res.denied, false);
    assert.strictEqual(res.mode, 'llm');
    assert.strictEqual(res.offline, false);
    assert.strictEqual(c.nav, 1);
    assert(/好的，正在打开案件/.test(res.reply) && /已打开案件列表/.test(res.reply));
    assert.strictEqual(calls.length, 1);
    assert.strictEqual(calls[0].args.text, '打开案件');
    assert.strictEqual(calls[0].args.source, 'text');
    assert.strictEqual(calls[0].args.context.page, 'assistant');
    assert.strictEqual(bus.getPending(), null);
    ok('LLM command executes mapped local command, reply aggregated, request context passed');
  }

  // 11b chat intent -> handled:false 交给 AI 对话
  {
    const { bus } = makeResolveBus(() => Promise.resolve(JSON.stringify({
      ok: true, request_id: 'ir_2', intent: 'chat', commands: [], reply: '', confidence: 0.9, mode: 'llm'
    })));
    const c = installLocalStubs(bus);
    const res = await bus.resolve('帮我总结一下案件', 'text');
    assert.strictEqual(res.handled, false);
    assert.strictEqual(res.mode, 'llm');
    assert.strictEqual(c.nav, 0);
    ok('intent=chat returns handled:false for AI chat chain');
  }

  // 11c 权限拒绝（手势默认关闭「修改设置」）
  {
    const { bus } = makeResolveBus(() => Promise.resolve(JSON.stringify({
      ok: true, request_id: 'ir_3', intent: 'command',
      commands: [{ commandId: 'settings.open', params: { group: 'common' }, risk: 'read', requiresConfirm: false, confidence: 0.9 }],
      reply: '打开设置', confidence: 0.9, mode: 'llm'
    })));
    const res = await bus.resolve('打开设置', 'gesture');
    assert.strictEqual(res.handled, true);
    assert.strictEqual(res.denied, true);
    assert.strictEqual(res.executed, false);
    assert(/未开启「修改设置」权限/.test(res.reply));
    assert.strictEqual(bus.getPending(), null);
    ok('gesture denied for settings-scope command (XZPerm enforced before execution)');
  }

  // 11d 序列中任一步权限不足 -> 整组中止，不执行前置步骤
  {
    const { bus } = makeResolveBus(() => Promise.resolve(JSON.stringify({
      ok: true, request_id: 'ir_4', intent: 'sequence',
      commands: [
        { commandId: 'nav.cases', params: {}, risk: 'read', requiresConfirm: false, confidence: 0.9 },
        { commandId: 'settings.open', params: {}, risk: 'read', requiresConfirm: false, confidence: 0.9 }
      ],
      reply: '打开案件并设置', confidence: 0.9, mode: 'llm'
    })));
    const c = installLocalStubs(bus);
    const res = await bus.resolve('打开案件然后打开设置', 'gesture');
    assert.strictEqual(res.handled, true);
    assert.strictEqual(res.denied, true);
    assert.strictEqual(res.executed, false);
    assert.strictEqual(c.nav, 0, 'no partial execution when permission precheck fails');
    assert(/未开启「修改设置」权限/.test(res.reply));
    ok('sequence permission precheck aborts whole group without partial execution');
  }

  // 11e requiresConfirm 整组待确认 -> 确认执行 / 取消清除（确认时不重复调用后端）
  {
    const seq = {
      ok: true, request_id: 'ir_5', intent: 'sequence',
      commands: [
        { commandId: 'settings.save', params: {}, risk: 'write', requiresConfirm: true, confidence: 0.9, reason: '保存配置' },
        { commandId: 'scene3d.open', params: {}, risk: 'read', requiresConfirm: false, confidence: 0.9 }
      ],
      reply: '将保存设置并打开现场3D', confidence: 0.9, mode: 'llm'
    };
    const { bus, calls } = makeResolveBus(() => Promise.resolve(JSON.stringify(seq)));
    const c = installLocalStubs(bus);
    const r1 = await bus.resolve('保存设置然后打开3D', 'text');
    assert.strictEqual(r1.handled, true);
    assert.strictEqual(r1.needConfirm, true);
    assert.strictEqual(r1.executed, false);
    assert.strictEqual(c.save, 0); assert.strictEqual(c.scene, 0);
    const pend = bus.getPending();
    assert(pend && pend.type === 'group' && pend.steps.length === 2, 'group pending stored');
    assert.strictEqual(pend.steps[0].commandId, 'settings.save');
    assert(/settings\.save/.test(r1.reply) && /scene3d\.open/.test(r1.reply) && /参数/.test(r1.reply) && /确认/.test(r1.reply));
    assert(/将保存设置并打开现场3D/.test(r1.reply), 'backend reply included in confirm prompt');
    const callCountAfterAsk = calls.length;

    const r2 = await bus.resolve('确认', 'text');
    assert.strictEqual(r2.handled, true);
    assert.strictEqual(r2.executed, true);
    assert.strictEqual(r2.denied, false);
    assert.strictEqual(c.save, 1); assert.strictEqual(c.scene, 1);
    assert(/设置已保存并生效/.test(r2.reply) && /已进入现场 3D/.test(r2.reply));
    assert.strictEqual(bus.getPending(), null);
    assert.strictEqual(calls.length, callCountAfterAsk, 'confirm handled locally without calling backend again');

    // 取消流程
    const r3 = await bus.resolve('保存设置然后打开3D', 'voice');
    assert.strictEqual(r3.needConfirm, true);
    const r4 = await bus.resolve('取消', 'voice');
    assert.strictEqual(r4.handled, true);
    assert.strictEqual(r4.executed, false);
    assert(/取消/.test(r4.reply));
    assert.strictEqual(bus.getPending(), null);
    assert.strictEqual(c.save, 1); assert.strictEqual(c.scene, 1);
    ok('group requiresConfirm: pending stores all steps+params, 确认 executes once, 取消 clears');
  }

  // 11f 后端 fallback 模式返回命令 -> 按命令执行并标记 offline
  {
    const { bus } = makeResolveBus(() => Promise.resolve(JSON.stringify({
      ok: true, request_id: 'ir_6', intent: 'command', mode: 'fallback',
      commands: [{ commandId: 'nav.cases', params: {}, risk: 'read', requiresConfirm: false, confidence: 0.6 }],
      reply: '离线规则模式：未连接可用的大模型，已按本地规则匹配命令，请人工核对后再执行。', confidence: 0.6
    })));
    const c = installLocalStubs(bus);
    const res = await bus.resolve('打开案件', 'text');
    assert.strictEqual(res.handled, true);
    assert.strictEqual(res.executed, true);
    assert.strictEqual(res.mode, 'fallback');
    assert.strictEqual(res.offline, true);
    assert(/离线规则模式/.test(res.reply) && /已打开案件列表/.test(res.reply));
    assert.strictEqual(c.nav, 1);
    ok('backend fallback mode with commands executes and marks offline');
  }

  // 11g 调用失败 / 超时 / 未登录 -> 本地 route 兜底并加【离线规则模式】前缀
  {
    const { bus } = makeResolveBus(() => Promise.resolve(JSON.stringify({ ok: false, code: 'E_INTERNAL', message: '模型不可用' })));
    const c = installLocalStubs(bus);
    const res = await bus.resolve('打开案件', 'text');
    assert.strictEqual(res.handled, true);
    assert.strictEqual(res.offline, true);
    assert.strictEqual(res.via, 'local');
    assert.strictEqual(c.nav, 1);
    assert(res.reply.indexOf('【离线规则模式】') === 0);
    assert(/已打开案件列表/.test(res.reply));
    ok('backend error falls back to local route with 离线规则模式 prefix');
  }
  {
    const { bus } = makeResolveBus(() => new Promise(() => {}), { resolveTimeoutMs: 30 });
    const c = installLocalStubs(bus);
    const t0 = Date.now();
    const res = await bus.resolve('打开案件', 'text');
    assert.strictEqual(res.handled, true);
    assert.strictEqual(res.offline, true);
    assert.strictEqual(c.nav, 1);
    assert(res.reply.indexOf('【离线规则模式】') === 0);
    assert(Date.now() - t0 < 1500, 'timeout should continue quickly');
    ok('resolve timeout falls back locally without hanging');
  }
  {
    const { bus, calls } = makeResolveBus(() => Promise.resolve(JSON.stringify({ ok: true, intent: 'command', commands: [] })),
      { isLogged: () => false });
    const c = installLocalStubs(bus);
    const res = await bus.resolve('打开案件', 'text');
    assert.strictEqual(res.handled, true);
    assert.strictEqual(res.offline, true);
    assert.strictEqual(c.nav, 1);
    assert.strictEqual(calls.length, 0, 'must not call backend before login');
    ok('not logged in skips backend and uses local fallback');
  }

  // 11h mode=fallback + intent=chat 且本地高置信匹配 -> 本地执行并提示离线
  {
    const { bus } = makeResolveBus(() => Promise.resolve(JSON.stringify({
      ok: true, intent: 'chat', mode: 'fallback', commands: [],
      reply: '离线规则模式：未连接可用的大模型，未匹配到可执行命令', confidence: 0.3
    })));
    const c = installLocalStubs(bus);
    const res = await bus.resolve('打开案件', 'text');
    assert.strictEqual(res.handled, true);
    assert.strictEqual(res.offline, true);
    assert.strictEqual(c.nav, 1);
    assert(res.reply.indexOf('【离线规则模式】') === 0);
    const miss = await bus.resolve('今天天气不错', 'text');
    assert.strictEqual(miss.handled, false);
    ok('fallback chat with local high-confidence match executes offline; unmatched stays unhandled');
  }

  // 11i executeRemote（面板点击执行器）+ 参数校验 + 真实 permSet 确认流程
  {
    const st = memStorage();
    const perm = createPerm({ storage: st });
    const { bus } = { bus: createBus({ perm, storage: st, resolveDeps: { isLogged: () => true, collectContext: () => ({}) } }) };
    registerAllCommands(bus, perm);
    const c = installLocalStubs(bus);
    const rOk = await bus.executeRemote('scene3d.fullscreen', { on: true }, { source: 'text', confirmed: true, remoteMeta: { risk: 'read', requiresConfirm: false } });
    assert.strictEqual(rOk.ok, true);
    assert.strictEqual(rOk.executed, true);
    assert.strictEqual(c.full, 1);
    assert(/已进入全屏浏览/.test(rOk.reply));
    const rBad = await bus.executeRemote('scene3d.fullscreen', {}, { source: 'text', confirmed: true, remoteMeta: { risk: 'read', requiresConfirm: false } });
    assert.strictEqual(rBad.ok, false);
    assert(/参数无效/.test(rBad.reply));
    const rUnknown = await bus.executeRemote('no.such', {}, { source: 'text', confirmed: true, remoteMeta: { risk: 'read', requiresConfirm: false } });
    assert.strictEqual(rUnknown.ok, false);
    ok('executeRemote validates params, maps via executor, reports errors');

    // 真实 perm.set：requiresConfirm -> 确认后 XZPerm.set 生效
    const calls2 = [];
    const { bus: bus2, perm: perm2 } = (() => {
      const s2 = memStorage();
      const p2 = createPerm({ storage: s2 });
      const b2 = createBus({
        perm: p2, storage: s2,
        resolveDeps: {
          isLogged: () => true,
          collectContext: () => ({}),
          callAction: (name, args) => {
            calls2.push({ name, args });
            return Promise.resolve(JSON.stringify({
              ok: true, request_id: 'ir_7', intent: 'command',
              commands: [{ commandId: 'perm.set', params: { source: 'voice', scope: 'settings', value: false }, risk: 'write', requiresConfirm: true, confidence: 0.9 }],
              reply: '关闭语音修改设置权限', confidence: 0.9, mode: 'llm'
            }));
          }
        }
      });
      registerAllCommands(b2, p2);
      return { bus: b2, perm: p2 };
    })();
    assert.strictEqual(perm2.get('voice', 'settings'), true);
    const pAsk = await bus2.resolve('关闭语音设置权限', 'voice');
    assert.strictEqual(pAsk.needConfirm, true);
    assert.strictEqual(perm2.get('voice', 'settings'), true);
    const pDo = await bus2.resolve('确认', 'voice');
    assert.strictEqual(pDo.handled, true);
    assert.strictEqual(pDo.executed, true);
    assert.strictEqual(perm2.get('voice', 'settings'), false);
    assert(/关闭/.test(pDo.reply) && /修改设置/.test(pDo.reply));
    ok('perm.set requiresConfirm then real XZPerm.set applies (voice:settings=false)');
  }

  // 11j capabilities 拉取
  {
    const { bus, calls } = makeResolveBus((name) => {
      if (name === 'intent.capabilities') {
        return Promise.resolve(JSON.stringify({
          ok: true, version: '1.0',
          categories: [{ id: 'scene3d', title: '现场三维' }],
          commands: [
            { id: 'scene3d.open', title: '打开现场三维', description: '打开现场三维', group: 'scene3d', scope: 'operate', risk: 'read', requiresConfirm: false, params: {} },
            { id: 'scene3d.fullscreen', title: '切换全屏', description: '全屏', group: 'scene3d', scope: 'operate', risk: 'read', requiresConfirm: false, params: { on: { type: 'boolean', required: true } } }
          ]
        }));
      }
      return Promise.resolve('{}');
    });
    const got = await bus.refreshCapabilities();
    assert(got && got.version === '1.0');
    const caps = bus.getCapabilities();
    assert.strictEqual(caps.loaded, true);
    assert.strictEqual(caps.remote, true);
    assert.strictEqual(caps.commands.length, 2);
    assert.strictEqual(caps.categories[0].title, '现场三维');
    assert.strictEqual(calls[0].name, 'intent.capabilities');
    const { bus: busFail } = makeResolveBus(() => Promise.resolve('not json'));
    assert.strictEqual(await busFail.refreshCapabilities(), null);
    ok('refreshCapabilities caches version/categories/commands; invalid payload ignored');
  }

  console.log('\nAll ' + passed + ' checks passed.');
})().catch((e) => {
  console.error('\nTEST FAILED:', e && e.stack ? e.stack : e);
  process.exit(1);
});
