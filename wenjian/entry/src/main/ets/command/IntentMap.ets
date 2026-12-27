// 桌面语义意图 commandId → 闻简真实执行器 映射表。
// 覆盖桌面能力目录全部 40 条：8 条映射到闻简真实页面/功能，其余 32 条明确回复“桌面端使用/暂不支持”，绝不假执行。
import { eventBus, Topics } from '../common/EventBus';
import { NAV_TAB_SETTINGS } from '../common/PresenceLogic';
import {
  commandPermissions,
  permissionActionLabel,
  permActionForScope,
  PermAction,
  PermSource,
  sourceLabel
} from './CommandPermissions';
import { commandBus, PERM_GROUP } from './CommandBus';
import { CmdDef } from './CommandTypes';
import { IntentCommand } from './IntentClient';

export type ExecFn = (source: PermSource) => string;
export type CheckFn = (source: PermSource) => string;

/** 单条意图命令的映射结果（exec=可执行；unsupported/invalid/unknown=只回复不执行） */
export class MappedCommand {
  kind: string = 'unknown';
  commandId: string = '';
  title: string = '';
  target: string = '';
  paramsText: string = '{}';
  action: PermAction | null = null;
  exempt: boolean = false;
  needConfirm: boolean = false;
  reply: string = '';
  run: ExecFn | null = null;
  precheck: CheckFn | null = null;
}

const DESKTOP_TITLES: Record<string, string> = {
  'nav.cases': '打开案件列表',
  'nav.persons': '打开人员列表',
  'nav.evidence': '打开证据列表',
  'nav.documents': '打开文书列表',
  'nav.deadlines': '打开期限列表',
  'nav.properties': '打开涉案财物列表',
  'nav.agents': '打开智能体页面',
  'nav.meetings': '打开会议审讯页面',
  'nav.audit': '打开审计日志页面',
  'nav.assistant': '打开智能助手页面',
  'settings.open': '打开设置面板',
  'settings.save': '保存设置',
  'scene3d.open': '打开现场三维',
  'scene3d.close': '关闭现场三维',
  'scene3d.fullscreen': '切换全屏',
  'scene3d.quality': '切换画质模式',
  'scene3d.plan': '切换平面图',
  'scene3d.measure': '三维测量',
  'scene3d.align': '模型对齐',
  'scene3d.section': '剖面视图',
  'scene3d.ortho': '正射顶视图',
  'scene3d.exportView': '导出三维视图',
  'scene3d.gesture': '开关手势控制',
  'scene3d.voice': '开关三维语音控制',
  'scene3d.env': '现场环境设置',
  'scene3d.persona': '切换数字人形象',
  'voice.listen': '开关语音聆听',
  'voice.call': '开关实时语音通话',
  'perm.set': '设置操作权限',
  'audit.verify': '校验审计链',
  'eval.run': '运行评测',
  'case.review.run': '运行卷宗审查',
  'case.review.start': '启动卷宗OCR审查',
  'agent.tick': '触发自动编排巡检',
  'agent.proposals.open': '打开提案中心',
  'kg.open': '打开知识图谱',
  'export.case.pdf': '导出案件PDF',
  'export.case.ofd': '导出案件OFD',
  'export.trace.pdf': '导出推理链PDF',
  'scan.merge': '融合现场扫描片段'
};

export const DESKTOP_COMMAND_COUNT: number = 40;

export function desktopCommandIds(): string[] {
  return Object.keys(DESKTOP_TITLES);
}

export function desktopTitle(id: string): string {
  const t: string = DESKTOP_TITLES[id];
  return typeof t === 'string' && t.length > 0 ? t : id;
}

export function paramsToText(params: Record<string, Object>): string {
  try {
    const s: string = JSON.stringify(params);
    return typeof s === 'string' && s.length > 0 ? s : '{}';
  } catch (e) {
    return '{}';
  }
}

function localPermissionDenied(localCmdId: string, source: PermSource): string {
  const def: CmdDef | null = commandBus.findDef(localCmdId);
  if (def === null) {
    return `指令映射缺失（${localCmdId}），已跳过执行。`;
  }
  if (def.group === PERM_GROUP) {
    return '';
  }
  const action: PermAction = permActionForScope(def.scope);
  if (commandPermissions.isAllowed(source, action)) {
    return '';
  }
  return `当前${sourceLabel(source)}来源的「${permissionActionLabel(action)}」权限已关闭，请在 设置 → 交互权限 中开启。`;
}

function settingsPermissionDenied(source: PermSource): string {
  if (commandPermissions.isAllowed(source, 'settings')) {
    return '';
  }
  return `当前${sourceLabel(source)}来源的「修改设置」权限已关闭，请在 设置 → 交互权限 中开启。`;
}

function permSetDenied(execSource: PermSource, target: PermSource, action: PermAction, want: boolean): string {
  if (commandPermissions.isAllowed(execSource, 'settings')) {
    return '';
  }
  // 防锁死：允许来源开启自己的修改设置权限
  if (want && target === execSource && action === 'settings') {
    return '';
  }
  return `当前${sourceLabel(execSource)}来源的「修改设置」权限已关闭，无法修改交互权限；请在 设置 → 交互权限 中操作。`;
}

function makeInvalid(cmd: IntentCommand, target: string, reply: string): MappedCommand {
  const m: MappedCommand = new MappedCommand();
  m.kind = 'invalid';
  m.commandId = cmd.commandId;
  m.title = desktopTitle(cmd.commandId);
  m.target = target;
  m.paramsText = paramsToText(cmd.params);
  m.reply = reply;
  return m;
}

function makeUnsupported(cmd: IntentCommand, reply: string): MappedCommand {
  const m: MappedCommand = new MappedCommand();
  m.kind = 'unsupported';
  m.commandId = cmd.commandId;
  m.title = desktopTitle(cmd.commandId);
  m.target = desktopTitle(cmd.commandId);
  m.paramsText = paramsToText(cmd.params);
  if (reply.length > 0) {
    m.reply = reply;
  } else {
    m.reply = `「${m.title}」（${cmd.commandId}）为犀照桌面端功能，闻简暂不支持，请在犀照桌面端使用。`;
  }
  return m;
}

function makeUnknown(cmd: IntentCommand): MappedCommand {
  const m: MappedCommand = new MappedCommand();
  m.kind = 'unknown';
  m.commandId = cmd.commandId;
  m.title = '未知指令';
  m.target = cmd.commandId;
  m.paramsText = paramsToText(cmd.params);
  m.reply = `无法识别的指令：${cmd.commandId}，已拒绝执行。`;
  return m;
}

function isConfirmRisk(cmd: IntentCommand): boolean {
  return cmd.requiresConfirm || cmd.risk === 'write' || cmd.risk === 'destructive';
}

/** 映射到闻简本地 CommandBus 指令：复用其真实执行器与执行前权限校验 */
function mappedLocal(cmd: IntentCommand, localCmdId: string, target: string, rawText: string,
  forceConfirm: boolean): MappedCommand {
  const def: CmdDef | null = commandBus.findDef(localCmdId);
  if (def === null) {
    return makeInvalid(cmd, target, `指令映射缺失（${cmd.commandId} → ${localCmdId}），已跳过执行。`);
  }
  const m: MappedCommand = new MappedCommand();
  m.kind = 'exec';
  m.commandId = cmd.commandId;
  m.title = def.title;
  m.target = target;
  m.paramsText = paramsToText(cmd.params);
  m.action = permActionForScope(def.scope);
  m.exempt = def.group === PERM_GROUP;
  m.needConfirm = forceConfirm || isConfirmRisk(cmd) || def.needConfirm;
  m.precheck = (source: PermSource): string => localPermissionDenied(localCmdId, source);
  m.run = (source: PermSource): string => {
    const r = commandBus.executeById(localCmdId, rawText, source);
    if (!r.handled) {
      return `指令未执行（本地映射 ${localCmdId} 不可用）。`;
    }
    return r.reply.length > 0 ? r.reply : '已执行。';
  };
  return m;
}

function mappedSettingsAdvanced(cmd: IntentCommand, label: string): MappedCommand {
  const m: MappedCommand = new MappedCommand();
  m.kind = 'exec';
  m.commandId = cmd.commandId;
  m.title = '打开设置面板';
  m.target = `设置分组：${label}`;
  m.paramsText = paramsToText(cmd.params);
  m.action = 'settings';
  m.exempt = false;
  m.needConfirm = isConfirmRisk(cmd);
  m.precheck = (source: PermSource): string => settingsPermissionDenied(source);
  m.run = (source: PermSource): string => {
    const denied: string = settingsPermissionDenied(source);
    if (denied.length > 0) {
      return denied;
    }
    eventBus.emit(Topics.NAV_TAB, { tab: NAV_TAB_SETTINGS });
    setTimeout((): void => {
      eventBus.emit(Topics.SETTINGS_FOCUS, { group: 'advanced' });
    }, 300);
    return `已打开设置页的${label}。`;
  };
  return m;
}

function mapSettingsOpen(cmd: IntentCommand, rawText: string): MappedCommand {
  const params: Record<string, Object> = cmd.params;
  const rawGroup: Object = params['group'];
  let group: string = 'common';
  if (rawGroup !== undefined && rawGroup !== null) {
    if (typeof rawGroup !== 'string') {
      return makeInvalid(cmd, '设置分组', '参数无效：settings.open 的 group 必须为字符串。');
    }
    const g: string = (rawGroup as string).trim();
    if (g.length > 0) {
      group = g;
    }
  }
  if (group === 'common') {
    return mappedLocal(cmd, 'settings.open.common', '设置分组：常用设置', rawText, false);
  }
  if (group === 'deepseek' || group === 'ai') {
    return mappedLocal(cmd, 'settings.open.ai', '设置分组：DeepSeek 与豆包', rawText, false);
  }
  if (group === 'voice') {
    return mappedLocal(cmd, 'settings.open.voice', '设置分组：语音与豆包配置', rawText, false);
  }
  if (group === 'sync') {
    return mappedLocal(cmd, 'settings.open.sync', '设置分组：同步与令牌', rawText, false);
  }
  if (group === 'permissions' || group === 'perm') {
    return mappedLocal(cmd, 'settings.open.perm', '设置分组：交互权限', rawText, false);
  }
  if (group === 'vision') {
    return mappedSettingsAdvanced(cmd, '高级设置（视觉覆盖）');
  }
  if (group === 'recon') {
    return mappedSettingsAdvanced(cmd, '高级设置（三维重建服务）');
  }
  if (group === 'advanced') {
    return mappedSettingsAdvanced(cmd, '高级设置');
  }
  return makeInvalid(cmd, '设置分组', `参数无效：不支持的设置分组「${group}」。`);
}

function mapVoiceListen(cmd: IntentCommand, rawText: string): MappedCommand {
  const rawOn: Object = cmd.params['on'];
  if (rawOn === undefined || rawOn === null || typeof rawOn !== 'boolean') {
    return makeInvalid(cmd, '语音聆听', '参数无效：voice.listen 需要布尔参数 on（true 开启 / false 关闭）。');
  }
  const on: boolean = rawOn as boolean;
  if (on) {
    // 闻简现有会议语音转写：开启聆听=开始会议（真实启动录音/转写），关闭=暂停会议
    return mappedLocal(cmd, 'meet.start', '开启会议语音聆听（开始会议）', rawText, false);
  }
  return mappedLocal(cmd, 'meet.pause', '关闭会议语音聆听（暂停会议）', rawText, false);
}

function mapPermSet(cmd: IntentCommand): MappedCommand {
  const rawSource: Object = cmd.params['source'];
  const rawScope: Object = cmd.params['scope'];
  const rawValue: Object = cmd.params['value'];
  if (rawSource === undefined || rawSource === null || typeof rawSource !== 'string' ||
    rawScope === undefined || rawScope === null || typeof rawScope !== 'string' ||
    rawValue === undefined || rawValue === null || typeof rawValue !== 'boolean') {
    return makeInvalid(cmd, '交互权限',
      '参数无效：perm.set 需要 source(voice/text/gesture)、scope(navigate/settings/operate) 与 value(布尔值)。');
  }
  const srcStr: string = (rawSource as string).trim();
  const scopeStr: string = (rawScope as string).trim();
  const want: boolean = rawValue as boolean;
  if (srcStr === 'gesture') {
    return makeUnsupported(cmd, '闻简暂不支持手势识别与手势权限设置，请在犀照桌面端使用。');
  }
  if (srcStr !== 'voice' && srcStr !== 'text') {
    return makeInvalid(cmd, '交互权限', `参数无效：perm.set 的 source 不支持「${srcStr}」。`);
  }
  if (scopeStr !== 'navigate' && scopeStr !== 'settings' && scopeStr !== 'operate') {
    return makeInvalid(cmd, '交互权限', `参数无效：perm.set 的 scope 不支持「${scopeStr}」。`);
  }
  const target: PermSource = srcStr === 'voice' ? 'voice' : 'text';
  let action: PermAction = 'control';
  if (scopeStr === 'settings') {
    action = 'settings';
  } else if (scopeStr === 'operate') {
    action = 'meeting';
  }
  const m: MappedCommand = new MappedCommand();
  m.kind = 'exec';
  m.commandId = cmd.commandId;
  m.title = '设置操作权限';
  m.target = `${sourceLabel(target)} · ${permissionActionLabel(action)}`;
  m.paramsText = paramsToText(cmd.params);
  m.action = 'settings';
  m.exempt = true;
  m.needConfirm = true;
  m.precheck = (source: PermSource): string => permSetDenied(source, target, action, want);
  m.run = (source: PermSource): string => {
    const denied: string = permSetDenied(source, target, action, want);
    if (denied.length > 0) {
      return denied;
    }
    const cur: boolean = commandPermissions.isAllowed(target, action);
    if (cur === want) {
      return `${sourceLabel(target)}来源的「${permissionActionLabel(action)}」权限已经是${want ? '开启' : '关闭'}状态。`;
    }
    commandPermissions.set(target, action, want);
    return `已${want ? '开启' : '关闭'}${sourceLabel(target)}的「${permissionActionLabel(action)}」权限。`;
  };
  return m;
}

/** 桌面 commandId → 可执行映射 / unsupported / unknown */
export function mapIntentCommand(cmd: IntentCommand, source: PermSource, rawText: string): MappedCommand {
  const id: string = cmd.commandId;
  if (id === 'nav.meetings') {
    return mappedLocal(cmd, 'nav.meeting', '切换到会议页', rawText, false);
  }
  if (id === 'nav.assistant') {
    return mappedLocal(cmd, 'nav.agent', '切换到闻简页（智能助手）', rawText, false);
  }
  if (id === 'scene3d.open') {
    return mappedLocal(cmd, 'nav.scene', '切换到现场（三维重建）页', rawText, false);
  }
  if (id === 'kg.open') {
    return mappedLocal(cmd, 'nav.knowledge', '切换到知识库页', rawText, false);
  }
  if (id === 'settings.save') {
    return mappedLocal(cmd, 'settings.save', '保存并应用当前设置', rawText, false);
  }
  if (id === 'settings.open') {
    return mapSettingsOpen(cmd, rawText);
  }
  if (id === 'voice.listen') {
    return mapVoiceListen(cmd, rawText);
  }
  if (id === 'perm.set') {
    return mapPermSet(cmd);
  }
  if (id === 'scan.merge') {
    return makeUnsupported(cmd, '闻简暂不支持现场扫描片段融合，请在犀照桌面端执行；如需协同扫描，可打开现场页的现场采集（扫描页）查看。');
  }
  if (id === 'voice.call') {
    return makeUnsupported(cmd,
      '闻简暂不支持实时语音通话（全双工通话），请在犀照桌面端使用；可使用会议语音转写或交互面板的语音输入。');
  }
  const title: string = DESKTOP_TITLES[id];
  if (typeof title === 'string' && title.length > 0) {
    return makeUnsupported(cmd, '');
  }
  return makeUnknown(cmd);
}
