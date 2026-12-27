// 内置指令注册：每条指令通过真实事件/页面机制执行（NAV_TAB / UI_COMMAND / SETTINGS_* / QC_ACTION）。
import { eventBus, Topics } from '../common/EventBus';
import {
  NAV_TAB_AGENT,
  NAV_TAB_KNOWLEDGE,
  NAV_TAB_MEETING,
  NAV_TAB_MINDMAP,
  NAV_TAB_MINUTES,
  NAV_TAB_SETTINGS,
  NAV_TAB_SITE
} from '../common/PresenceLogic';
import { CmdDef, CmdScope, normalizeText } from './CommandTypes';
import { commandBus, CmdRunner, PERM_GROUP } from './CommandBus';
import {
  commandPermissions,
  PermAction,
  PermSource,
  permissionActionLabel,
  sourceLabel
} from './CommandPermissions';

let built: boolean = false;

function mkDef(
  id: string,
  title: string,
  group: string,
  scope: CmdScope,
  aliases: string[],
  keywords: string[],
  needConfirm: boolean
): CmdDef {
  return {
    id: id,
    title: title,
    group: group,
    aliases: aliases,
    keywords: keywords,
    scope: scope,
    needConfirm: needConfirm
  };
}

function navRunner(tab: number, label: string, action: string, segment?: string): CmdRunner {
  return (def: CmdDef, input: string, source: PermSource): string => {
    if (tab >= 0) {
      if (segment !== undefined && segment.length > 0) {
        eventBus.emit(Topics.NAV_TAB, { tab: tab, segment: segment });
      } else {
        eventBus.emit(Topics.NAV_TAB, { tab: tab });
      }
    }
    if (action.length > 0) {
      eventBus.emit(Topics.UI_COMMAND, { action: action });
    }
    return `已切换到${label}。`;
  };
}

/** 会议类动作：先切到会议 Tab，延迟派发 UI_COMMAND，保证会议页已挂载并响应。 */
function meetingAction(action: string, reply: string): CmdRunner {
  return (def: CmdDef, input: string, source: PermSource): string => {
    eventBus.emit(Topics.NAV_TAB, { tab: NAV_TAB_MEETING });
    setTimeout((): void => {
      eventBus.emit(Topics.UI_COMMAND, { action: action });
    }, 350);
    return reply;
  };
}

function focusSettings(group: string, reply: string): CmdRunner {
  return (def: CmdDef, input: string, source: PermSource): string => {
    eventBus.emit(Topics.NAV_TAB, { tab: NAV_TAB_SETTINGS });
    setTimeout((): void => {
      eventBus.emit(Topics.SETTINGS_FOCUS, { group: group });
    }, 300);
    return reply;
  };
}

function parseOnOff(input: string): number {
  const n: string = normalizeText(input);
  const offWords: string[] = ['关闭', '关掉', '禁用', '停用', '取消', '不要', '禁止', '别'];
  const onWords: string[] = ['开启', '打开', '启用', '允许', '恢复'];
  for (let i: number = 0; i < offWords.length; i++) {
    if (n.indexOf(offWords[i]) >= 0) {
      return 0;
    }
  }
  for (let i: number = 0; i < onWords.length; i++) {
    if (n.indexOf(onWords[i]) >= 0) {
      return 1;
    }
  }
  return -1;
}

function permRunner(target: PermSource, action: PermAction): CmdRunner {
  return (def: CmdDef, input: string, source: PermSource): string => {
    const mode: number = parseOnOff(input);
    const capLabel: string = permissionActionLabel(action);
    if (mode < 0) {
      return `请说“开启${sourceLabel(target)}${capLabel}权限”或“关闭${sourceLabel(target)}${capLabel}权限”。`;
    }
    const want: boolean = mode === 1;
    const cur: boolean = commandPermissions.isAllowed(target, action);
    if (cur === want) {
      return `${sourceLabel(target)}来源的「${capLabel}」权限已经是${want ? '开启' : '关闭'}状态。`;
    }
    // 防锁死：来源自身的「修改设置」被关闭后，仍允许它开启自己的修改设置权限；其余修改一律拒绝
    const srcSettings: boolean = commandPermissions.isAllowed(source, 'settings');
    if (!srcSettings) {
      const recover: boolean = want && target === source && action === 'settings';
      if (!recover) {
        return `当前${sourceLabel(source)}来源的「修改设置」权限已关闭，无法修改交互权限；请在 设置 → 交互权限 中操作。`;
      }
    }
    commandPermissions.set(target, action, want);
    return `已${want ? '开启' : '关闭'}${sourceLabel(target)}的「${capLabel}」权限。`;
  };
}

export function ensureBuiltinCommands(): void {
  if (built) {
    return;
  }
  built = true;
  registerNavigation();
  registerMeeting();
  registerScan();
  registerSettings();
  registerPermission();
  registerQc();
}

function registerNavigation(): void {
  commandBus.register(
    mkDef('nav.meeting', '打开会议页', '导航', 'navigate',
      ['会议', '打开会议', '进入会议', '回到会议', '会议页', '会议页面', '切换到会议'], ['会议'], false),
    navRunner(NAV_TAB_MEETING, '会议页', ''));

  commandBus.register(
    mkDef('nav.minutes', '打开纪要页', '导航', 'navigate',
      ['纪要', '打开纪要', '进入纪要', '纪要页', '查看纪要', '切换到纪要', '会议纪要'], ['纪要'], false),
    navRunner(NAV_TAB_MINUTES, '纪要页', ''));

  commandBus.register(
    mkDef('nav.mindmap', '打开思维图页', '导航', 'navigate',
      ['思维图', '打开思维图', '进入思维图', '思维导图', '脑图', '打开脑图', '切换到思维图'], ['思维图'], false),
    navRunner(NAV_TAB_MINDMAP, '思维图页', ''));

  commandBus.register(
    mkDef('nav.knowledge', '打开知识库页', '导航', 'navigate',
      ['知识库', '打开知识库', '进入知识库', '资料库', '打开资料库', '切换到知识库'], ['知识库'], false),
    navRunner(NAV_TAB_KNOWLEDGE, '知识库页', ''));

  commandBus.register(
    mkDef('nav.scene', '打开现场页', '导航', 'navigate',
      ['现场', '现场页', '现场模拟', '现场3d', '三维现场', '看现场', '打开现场', '进入现场', '切换到现场'],
      ['现场', '打开'], false),
    navRunner(NAV_TAB_SITE, '现场（三维重建）页', '', 'recon'));

  commandBus.register(
    mkDef('nav.scan', '打开现场采集页', '导航', 'navigate',
      ['扫描', '扫描页', '扫描现场', '现场扫描', '打开扫描', '进入扫描', '协同扫描', '开始协同扫描', '打开协同扫描',
        '现场采集', '打开现场采集', '进入现场采集', '采集中心'],
      ['扫描', '打开'], false),
    navRunner(NAV_TAB_SITE, '现场（现场采集）页', '', 'capture'));

  commandBus.register(
    mkDef('nav.agent', '打开闻简页', '导航', 'navigate',
      ['闻简', '闻简页', '打开闻简', '进入闻简', '闻简助手', '打开闻简助手', '犀照助手'], ['闻简'], false),
    navRunner(NAV_TAB_AGENT, '闻简页', ''));

  commandBus.register(
    mkDef('nav.settings', '打开设置页', '导航', 'navigate',
      ['设置', '设置页', '打开设置', '进入设置', '偏好设置', '配置', '打开配置', '进入配置', '系统设置'],
      ['设置', '打开'], false),
    navRunner(NAV_TAB_SETTINGS, '设置页', ''));

  commandBus.register(
    mkDef('nav.more', '打开更多面板', '导航', 'navigate',
      ['更多', '打开更多', '更多页', '更多功能', '展开更多'], ['更多'], false),
    navRunner(-1, '更多面板', 'open_more'));

  commandBus.register(
    mkDef('nav.recon', '打开三维重建', '现场/扫描', 'scan',
      ['打开重建', '进入重建', '重建', '三维重建', '打开三维重建', '重建现场'], ['重建'], false),
    navRunner(NAV_TAB_SITE, '现场（三维重建）页', '', 'recon'));
}

function registerMeeting(): void {
  commandBus.register(
    mkDef('meet.start', '开始会议', '会议', 'operate',
      ['开始会议', '开会', '开始开会', '启动会议', '开始记录', '开始录音', '开始记录会议', '启动记录'],
      ['开始', '会议'], false),
    meetingAction('start', '已切换到会议页并发送开始会议指令。'));

  commandBus.register(
    mkDef('meet.pause', '暂停会议', '会议', 'operate',
      ['暂停会议', '暂停记录', '暂停录音', '暂停一下', '先暂停', '暂停'],
      ['暂停', '会议'], false),
    meetingAction('pause', '已切换到会议页并发送暂停会议指令。'));

  commandBus.register(
    mkDef('meet.resume', '继续会议', '会议', 'operate',
      ['继续会议', '恢复会议', '继续记录', '继续录音', '继续开会', '继续吧'],
      ['继续', '会议'], false),
    meetingAction('resume', '已切换到会议页并发送继续会议指令。'));

  commandBus.register(
    mkDef('meet.stop', '结束会议', '会议', 'operate',
      ['结束会议', '停止会议', '结束记录', '停止记录', '散会', '会议结束', '结束开会', '停止开会',
        '生成纪要', '会议总结', '生成会议纪要', '生成会议总结'],
      ['结束', '会议'], true),
    meetingAction('stop', '已切换到会议页并发送结束会议指令，完成后将进入纪要页。'));

  commandBus.register(
    mkDef('meet.scan_screen', '扫描大屏', '会议', 'scan',
      ['扫描大屏', '拍屏', '拍大屏', '识别大屏', '扫描屏幕', '扫屏', '拍一下大屏'],
      ['扫描', '大屏'], false),
    meetingAction('scan', '已切换到会议页并开始扫描大屏。'));
}

function registerScan(): void {
  commandBus.register(
    mkDef('scan.continuous_on', '开启连续看屏', '扫描', 'scan',
      ['开启连续看屏', '打开连续看屏', '开始连续看屏', '连续看屏', '进入连续看屏'],
      ['看屏', '开启'], false),
    meetingAction('continuous_on', '正在切换到会议页并开启连续看屏。'));

  commandBus.register(
    mkDef('scan.continuous_off', '关闭连续看屏', '扫描', 'scan',
      ['关闭连续看屏', '停止连续看屏', '停止看屏', '关闭看屏', '退出看屏'],
      ['看屏', '关闭'], false),
    meetingAction('continuous_off', '正在切换到会议页并关闭连续看屏。'));
}

function registerSettings(): void {
  commandBus.register(
    mkDef('settings.open.ai', '打开 AI 配置', '设置', 'settings',
      ['AI配置', '打开AI配置', '进入AI配置', 'AI设置', '打开AI设置', 'DeepSeek配置', '配置DeepSeek',
        '大模型配置', '打开模型配置', 'API配置', '密钥配置'],
      ['AI', '配置'], false),
    focusSettings('ai', '已打开设置页的 DeepSeek 与豆包配置。'));

  commandBus.register(
    mkDef('settings.open.voice', '打开语音配置', '设置', 'settings',
      ['语音配置', '打开语音配置', '语音设置', '打开语音设置', '豆包配置', '配置豆包', '实时转写配置'],
      ['语音', '设置'], false),
    focusSettings('voice', '已打开设置页的语音与豆包配置。'));

  commandBus.register(
    mkDef('settings.open.sync', '打开同步令牌配置', '设置', 'settings',
      ['同步令牌', '打开同步令牌', '同步令牌配置', '打开同步令牌配置', '令牌配置', '配置同步令牌',
        '桌面同步令牌', 'Agent配置', '犀照Agent', '同步配置'],
      ['同步', '令牌'], false),
    focusSettings('sync', '已打开设置页的同步与令牌配置。'));

  commandBus.register(
    mkDef('settings.open.common', '打开常用设置', '设置', 'settings',
      ['常用设置', '打开常用设置', '打开常用'], [], false),
    focusSettings('common', '已打开设置页的常用设置。'));

  commandBus.register(
    mkDef('settings.open.perm', '打开交互权限设置', '设置', 'settings',
      ['交互权限', '交互权限配置', '打开交互权限', '权限设置', '打开权限设置', '权限配置'],
      ['权限', '设置'], false),
    focusSettings('perm', '已打开设置页的交互权限。'));

  commandBus.register(
    mkDef('settings.save', '保存设置', '设置', 'settings',
      ['保存设置', '保存配置', '保存AI配置', '保存密钥', '保存并应用'],
      ['保存', '设置'], true),
    (def: CmdDef, input: string, source: PermSource): string => {
      eventBus.emit(Topics.NAV_TAB, { tab: NAV_TAB_SETTINGS });
      setTimeout((): void => {
        eventBus.emit(Topics.SETTINGS_SAVE, { from: source });
      }, 300);
      return '已切换到设置页并发送保存设置指令。';
    });
}

function registerPermission(): void {
  commandBus.register(
    mkDef('perm.voice.control', '语音打开/切换功能权限', PERM_GROUP, 'settings',
      ['语音打开权限', '语音切换功能权限', '语音切换权限', '语音功能权限'], [], false),
    permRunner('voice', 'control'));

  commandBus.register(
    mkDef('perm.voice.settings', '语音修改设置权限', PERM_GROUP, 'settings',
      ['语音设置权限', '语音修改设置权限', '语音设置修改权限'], [], false),
    permRunner('voice', 'settings'));

  commandBus.register(
    mkDef('perm.voice.meeting', '语音执行会议操作权限', PERM_GROUP, 'settings',
      ['语音会议权限', '语音会议操作权限', '语音执行会议操作权限'], [], false),
    permRunner('voice', 'meeting'));

  commandBus.register(
    mkDef('perm.text.control', '文字打开/切换功能权限', PERM_GROUP, 'settings',
      ['文字打开权限', '文字切换功能权限', '文字切换权限', '文字功能权限'], [], false),
    permRunner('text', 'control'));

  commandBus.register(
    mkDef('perm.text.settings', '文字修改设置权限', PERM_GROUP, 'settings',
      ['文字设置权限', '文字修改设置权限', '文字设置修改权限'], [], false),
    permRunner('text', 'settings'));

  commandBus.register(
    mkDef('perm.text.meeting', '文字执行会议操作权限', PERM_GROUP, 'settings',
      ['文字会议权限', '文字会议操作权限', '文字执行会议操作权限'], [], false),
    permRunner('text', 'meeting'));
}

function registerQc(): void {
  commandBus.register(
    mkDef('qc.panel', '切换质控面板', '质控', 'operate',
      ['质控面板', '切换质控面板', '打开质控面板', '关闭质控面板', '收起质控', '展开质控',
        '收起质控面板', '展开质控面板'], ['质控', '面板'], false),
    (def: CmdDef, input: string, source: PermSource): string => {
      eventBus.emit(Topics.QC_ACTION, { action: 'toggle' });
      return '已切换质控面板展开状态。';
    });

  commandBus.register(
    mkDef('qc.ignore_all', '忽略全部质控', '质控', 'operate',
      ['忽略全部质控', '忽略全部告警', '忽略所有质控', '忽略所有告警', '清空质控', '清空告警',
        '清空质控告警', '忽略全部质控提示'], ['忽略', '质控'], true),
    (def: CmdDef, input: string, source: PermSource): string => {
      eventBus.emit(Topics.QC_ACTION, { action: 'ignore_all' });
      return '已忽略全部质控提示。';
    });
}
