// 设置页：顶部搜索 + 折叠分组（常用 / DeepSeek 与豆包 / 同步与令牌 / 交互权限 / 高级）。
// 默认只展开“常用”，搜索时自动展开匹配分组并高亮；原有字段、保存/同步/检测逻辑全部保留。
import { ApiConfig } from '../adapters/ApiConfig';
import { Theme } from '../theme/Theme';
import { eventBus, Topics } from '../common/EventBus';
import { promptAction } from '@kit.ArkUI';
import { common } from '@kit.AbilityKit';
import { DeepSeekAdapter, ChatMessage } from '../adapters/DeepSeekAdapter';
import { LocalModelClient } from '../ai/LocalModelClient';
import { ModelRouter, RouteDecision } from '../ai/ModelRouter';
import { CameraDiagnostics } from '../vision/CameraDiagnostics';
import { Clipboard } from '../common/Clipboard';
import { Compliance, PERMISSION_TEXT, PRIVACY_TEXT, TERMS_TEXT } from '../common/Compliance';
import { speechAdapter } from '../speech/SpeechAdapter';
import { CoreProbeResult } from '../speech/CoreSpeechEngine';
import { agentRepo } from '../agent/AgentRepository';
import { apiConfigSync } from '../agent/ApiConfigSync';
import { syncQueue } from '../data/SyncQueue';
import {
  commandPermissions,
  PermissionMatrix,
  PermAction,
  PermSource
} from '../command/CommandPermissions';
import { intentClient } from '../command/IntentClient';
import { presenceSettings } from '../common/PresenceSettings';
import { captureSettings } from '../common/CaptureSettings';
import { timeSync } from '../common/TimeSync';
import { PageHeader } from '../components/PageHeader';
import { stepReporter } from '../common/StepReporter';

const TITLE_COMMON: string[] = ['常用'];
const KEYS_COMMON: string[] = [
  '常用', 'ai', '开关', '统一', '路由', '模型', '音色', '配音', 'tts', 'voice',
  '语音后端', '实时转写', '转写', '后端', '识别', '端侧', '引擎', 'core', '检测', '离线', '保存', '应用',
  '省电', '低端', '性能', 'exif', 'gps', '定位', '隐私', '剥离', '图片'
];

const TITLE_AI: string[] = ['deepseek 与豆包', 'deepseek', '豆包', '密钥', '端点', '语音配置'];
const KEYS_AI: string[] = [
  'deepseek', '豆包', '密钥', 'key', 'api', '端点', '地址', 'appid', '应用',
  '识别语言', '语言', '方言', 'asr', 'ws', 'websocket', 'tts', '语音'
];

const TITLE_SYNC: string[] = ['同步与令牌', '同步', '令牌'];
const KEYS_SYNC: string[] = [
  '同步', '令牌', 'token', 'agent', '状态', '已配置', 'x-sync-token',
  '明文', 'http', '安全', '队列', '待处理', '失败',
  '提示', '推送', '通知', '智能提示', '勿扰', '仅角标', 'presence', 'push'
];

const TITLE_PERM: string[] = ['交互权限', '权限'];
const KEYS_PERM: string[] = [
  '交互权限', '权限', '语音', '文字', '打开', '切换', '修改设置', '会议', '状态', '已开启', '已关闭'
];

const TITLE_ADV: string[] = ['高级'];
const KEYS_ADV: string[] = [
  '高级', '本地', '模型', 'ollama', 'vllm', 'lm studio', 'localai', '局域网', '探测',
  '视觉', 'vision', '覆盖', '视频', 'render', '生成', 'asr', 'resource', '资源', '端点',
  'tts', 'tts3', '集群', 'cluster', '人脸', 'face', '测试', 'deepseek', '连接',
  '相机', '自检', '诊断', 'camera', '路由', 'routing', '合规', '隐私', '协议', '说明', '撤回',
  '用户协议', '隐私政策', '权限说明'
];

@Component
export struct SettingsPage {
  @State private deepseekKey: string = '';
  @State private deepseekBase: string = '';
  @State private doubaoAppId: string = '';
  @State private doubaoKey: string = '';
  @State private asrWs: string = '';
  @State private ttsWs: string = '';
  @State private asrBackend: string = 'auto';
  @State private asrLang: string = 'zh-CN';
  @State private advanced: boolean = false;
  @State private status: string = '';
  @State private aiUnified: boolean = true;

  @State private query: string = '';
  @State private expandedCommon: boolean = true;
  @State private expandedAi: boolean = false;
  @State private expandedSync: boolean = false;
  @State private expandedPerm: boolean = false;
  @State private expandedAdvanced: boolean = false;

  @State private localBase: string = 'http://127.0.0.1:11434/v1';
  @State private localChat: string = 'qwen3.5:9b';
  @State private localEmbed: string = 'bge-m3';
  @State private localKey: string = '';
  @State private visionBase: string = '';
  @State private visionKey: string = '';
  @State private visionModel: string = '';
  @State private renderUrl: string = '';
  @State private renderKey: string = '';
  @State private ttsVoice: string = '';
  @State private asrResource: string = '';
  @State private ttsCluster: string = '';
  @State private tts3Model: string = '';
  @State private faceBase: string = '';
  @State private faceKey: string = '';
  @State private diag: string = '';
  @State private routes: RouteDecision[] = [];
  @State private coreReady: boolean = false;
  @State private coreMsg: string = '';
  // 桌面同步令牌（统一写入 agentRepo，供 SyncQueue/AgentPage/Scan3DPage 共用）
  @State private agentBase: string = '';
  @State private agentBaseInput: string = '';
  @State private agentTokenInput: string = '';
  @State private agentTokenSaved: boolean = false;
  @State private agentAuthError: boolean = false;
  @State private agentSaveMsg: string = '';
  @State private agentQueueCount: number = 0;
  @State private agentFailedCount: number = 0;
  @State private timeOffsetText: string = '';
  @State private timeOffsetLarge: boolean = false;
  @State private timeSyncBusy: boolean = false;
  // 犀照智能轻提示开关（持久化 preferences yixiang_ui）
  @State private pushEnabled: boolean = true;
  @State private pushDnd: boolean = false;
  // ===== 采集增强：省电/低端机模式 + 上传前剥离 EXIF/GPS =====
  @State private lowModeOn: boolean = false;
  @State private perfStateText: string = '';
  @State private perfSuggestion: string = '';
  @State private exifStripOn: boolean = true;
  @State private perfBusy: boolean = false;
  private agentQueueListener: () => void = (): void => {};
  // 交互权限（语音/文字 × 三类能力，持久化 preferences xh_perm）
  @State private perm: PermissionMatrix = new PermissionMatrix();
  private scroller: Scroller = new Scroller();

  private focusSub: (p: Record<string, Object>) => void = (p): void => {
    const group: string = (p['group'] as string) ?? 'common';
    this.query = '';
    this.expandedCommon = group === 'common';
    this.expandedAi = group === 'ai' || group === 'voice';
    this.expandedSync = group === 'sync';
    this.expandedPerm = group === 'perm';
    this.expandedAdvanced = group === 'advanced';
    const y: number = group === 'common' ? 0 : (group === 'voice' ? 330 : 110);
    setTimeout((): void => {
      try {
        this.scroller.scrollTo({ xOffset: 0, yOffset: y, animation: { duration: 220, curve: Curve.EaseOut } });
      } catch (e) {
        // 容器尚未挂载时忽略
      }
    }, 80);
  };

  private saveSub: (p: Record<string, Object>) => void = (): void => {
    void this.save();
  };

  private permSub: (p: Record<string, Object>) => void = (): void => {
    this.perm = commandPermissions.snapshot();
  };

  aboutToAppear(): void {
    const c = ApiConfig.getInstance().get();
    this.deepseekKey = c.deepseekKey;
    this.deepseekBase = c.deepseekBase;
    this.doubaoAppId = c.doubaoAppId;
    this.doubaoKey = c.doubaoKey;
    this.asrWs = c.doubaoAsrWs;
    this.ttsWs = c.doubaoTtsWs;
    this.asrBackend = c.asrBackend;
    this.asrLang = c.asrLanguage;
    this.aiUnified = c.unifiedDeepSeek;
    this.localBase = c.localBase;
    this.localChat = c.localChatModel;
    this.localEmbed = c.localEmbedModel;
    this.localKey = c.localKey;
    this.visionBase = c.visionBase;
    this.visionKey = c.visionKey;
    this.visionModel = c.visionModel;
    this.renderUrl = c.renderServiceUrl;
    this.renderKey = c.renderApiKey;
    this.ttsVoice = c.doubaoTtsVoice;
    this.asrResource = c.asrResourceId;
    this.ttsCluster = c.doubaoTtsCluster;
    this.tts3Model = c.doubaoTts3Model;
    this.faceBase = c.faceBase;
    this.faceKey = c.faceKey;
    this.routes = ModelRouter.table();
    this.coreReady = speechAdapter.isCoreReady();
    this.coreMsg = this.coreReady ? '已就绪' : '未检测（点击右侧按钮检测端侧引擎）';
    this.perm = commandPermissions.snapshot();
    try {
      const ctx: common.UIAbilityContext = getContext(this) as common.UIAbilityContext;
      commandPermissions.ensure(ctx).then((): void => {
        this.perm = commandPermissions.snapshot();
      }).catch((e: Object): void => {
        console.error(`[Settings] perm ensure: ${JSON.stringify(e)}`);
      });
    } catch (e) { /* ignore */ }
    eventBus.on(Topics.SETTINGS_FOCUS, this.focusSub);
    eventBus.on(Topics.SETTINGS_SAVE, this.saveSub);
    eventBus.on(Topics.PERM_CHANGED, this.permSub);
    try {
      this.agentQueueListener = (): void => { void this.refreshAgentQueue(); };
      syncQueue.addListener(this.agentQueueListener);
      void this.refreshAgentQueue();
    } catch (e) { /* ignore */ }
    void this.initAgentConfig();
    try {
      const ctx: common.UIAbilityContext = getContext(this) as common.UIAbilityContext;
      presenceSettings.ensureInit(ctx).then((): void => {
        const ps = presenceSettings.get();
        this.pushEnabled = ps.enabled;
        this.pushDnd = ps.dnd;
      }).catch((e: Object): void => {
        console.error(`[Settings] presence settings: ${JSON.stringify(e)}`);
      });
    } catch (e) { /* ignore */ }
    try {
      const ctx2: common.UIAbilityContext = getContext(this) as common.UIAbilityContext;
      captureSettings.ensureInit(ctx2).then((): void => {
        this.syncCaptureSettings();
      }).catch((e: Object): void => {
        console.error(`[Settings] capture settings: ${JSON.stringify(e)}`);
      });
    } catch (e) { /* ignore */ }
  }

  private syncCaptureSettings(): void {
    this.lowModeOn = captureSettings.isLowMode();
    this.perfStateText = captureSettings.getPerfStateText();
    this.perfSuggestion = captureSettings.getDeviceSuggestion();
    this.exifStripOn = captureSettings.isExifStripEnabled();
  }

  private async toggleLowMode(on: boolean): Promise<void> {
    if (this.perfBusy) {
      return;
    }
    this.perfBusy = true;
    this.lowModeOn = on;
    try {
      await captureSettings.setLowModeEnabled(on);
      this.syncCaptureSettings();
      promptAction.showToast({ message: on ? '已开启省电/低端机模式' : '已关闭省电/低端机模式' });
      const dl: Record<string, Object> = {};
      dl['option'] = 'low_mode';
      dl['value'] = on;
      stepReporter.step('settings', 'updated', undefined, undefined, 'ok', dl);
    } catch (e) {
      // 持久化失败时回滚开关显示，避免界面与真实设置不一致
      this.syncCaptureSettings();
      promptAction.showToast({ message: `切换失败：${JSON.stringify(e)}` });
    } finally {
      this.perfBusy = false;
    }
  }

  private async toggleExifStrip(on: boolean): Promise<void> {
    this.exifStripOn = on;
    try {
      await captureSettings.setExifStripEnabled(on);
      promptAction.showToast({ message: on ? '上传图片前将剥离 EXIF/GPS' : '已关闭 EXIF/GPS 剥离（原图直传）' });
      const de: Record<string, Object> = {};
      de['option'] = 'exif_strip';
      de['value'] = on;
      stepReporter.step('settings', 'updated', undefined, undefined, 'ok', de);
    } catch (e) {
      // 保存失败回滚显示为真实持久化值
      this.syncCaptureSettings();
      promptAction.showToast({ message: `保存失败：${JSON.stringify(e)}` });
    }
  }

  aboutToDisappear(): void {
    eventBus.off(Topics.SETTINGS_FOCUS, this.focusSub);
    eventBus.off(Topics.SETTINGS_SAVE, this.saveSub);
    eventBus.off(Topics.PERM_CHANGED, this.permSub);
    try { syncQueue.removeListener(this.agentQueueListener); } catch (e) { /* ignore */ }
  }

  private async initAgentConfig(): Promise<void> {
    try {
      const ctx: common.UIAbilityContext = getContext(this) as common.UIAbilityContext;
      await agentRepo.ensureInit(ctx);
      const cfg = agentRepo.getConfig();
      this.agentBase = cfg.baseUrl;
      this.agentBaseInput = cfg.baseUrl;
      this.agentTokenInput = cfg.token;
      this.agentTokenSaved = cfg.token.trim().length > 0;
      this.agentAuthError = syncQueue.hasAuthError();
    } catch (e) { /* ignore */ }
    this.refreshTimeOffsetUi();
    void this.syncTimeNow();
  }

  private refreshTimeOffsetUi(): void {
    this.timeOffsetText = timeSync.timeOffsetText();
    this.timeOffsetLarge = timeSync.isLargeOffset();
  }

  private async syncTimeNow(): Promise<void> {
    if (this.timeSyncBusy) {
      return;
    }
    this.timeSyncBusy = true;
    try {
      await timeSync.syncNow();
    } catch (e) { /* 失败已在 TimeSync 内标记未同步 */ }
    this.timeSyncBusy = false;
    this.refreshTimeOffsetUi();
    stepReporter.step('settings', 'time_synced', undefined, undefined, 'ok');
  }

  private async refreshAgentQueue(): Promise<void> {
    try {
      const arr = await syncQueue.list();
      let failed: number = 0;
      for (const t of arr) {
        if (t.status === 'failed_manual' || t.status === 'session_invalid') {
          failed++;
        }
      }
      if (this.agentQueueCount !== arr.length) { this.agentQueueCount = arr.length; }
      if (this.agentFailedCount !== failed) { this.agentFailedCount = failed; }
      const auth: boolean = syncQueue.hasAuthError();
      if (this.agentAuthError !== auth) { this.agentAuthError = auth; }
    } catch (e) { /* ignore */ }
  }

  private async saveAgentConn(): Promise<void> {
    const base: string = this.agentBaseInput.trim();
    const lower: string = base.toLowerCase();
    if (base.length > 0 && !lower.startsWith('http://') && !lower.startsWith('https://')) {
      this.agentSaveMsg = '桌面地址必须以 http:// 或 https:// 开头';
      promptAction.showToast({ message: this.agentSaveMsg });
      return;
    }
    const token: string = this.agentTokenInput.trim();
    await agentRepo.saveConfig(base, token);
    apiConfigSync.invalidate();
    this.agentBase = base;
    this.agentBaseInput = base;
    this.agentTokenInput = token;
    this.agentTokenSaved = token.length > 0;
    this.agentAuthError = false;
    this.agentSaveMsg = base.length > 0 ? '犀照连接设置已保存，正在同步 AI 配置…' : '已清空犀照连接地址';
    await syncQueue.refreshAfterConfigChange();
    this.refreshTimeOffsetUi();
    void this.syncTimeNow();
    await this.refreshAgentQueue();
    // 令牌/地址变化后刷新桌面语义能力目录缓存（仅用于说明/UI）
    intentClient.fetchCapabilities(true).catch((e: Object): void => {
      console.warn(`[Settings] capabilities refresh: ${JSON.stringify(e)}`);
    });
    promptAction.showToast({ message: base.length > 0 ? '犀照连接设置已保存' : '已清空犀照连接地址' });
    // 保存后立即拉取桌面 AI 配置（DeepSeek/豆包），无需等开会才生效
    if (base.length > 0 && token.length > 0) {
      let synced: boolean = false;
      try {
        synced = await apiConfigSync.syncFromXizhao(true);
      } catch (e) {
        synced = false;
      }
      this.agentSaveMsg = synced
        ? '犀照连接设置已保存，已同步 AI 配置'
        : '犀照连接已保存；AI 配置同步失败（请核对令牌或检查桌面服务是否运行）';
    }
    const dk: Record<string, Object> = {};
    dk['hasBase'] = base.length > 0;
    dk['hasToken'] = token.length > 0;
    stepReporter.step('settings', 'sync_config_saved', undefined, undefined, 'ok', dk);
  }

  private async save(): Promise<void> {
    const cfg = ApiConfig.getInstance();
    const cur = cfg.get();
    const dsBase: string = this.deepseekBase.trim().length > 0 ? this.deepseekBase.trim()
      : (cur.deepseekBase.trim().length > 0 ? cur.deepseekBase : 'https://api.deepseek.com');
    const asrWs: string = this.asrWs.trim().length > 0 ? this.asrWs.trim() : cur.doubaoAsrWs;
    const ttsWs: string = this.ttsWs.trim().length > 0 ? this.ttsWs.trim() : cur.doubaoTtsWs;
    const ttsVoice: string = this.ttsVoice.trim().length > 0 ? this.ttsVoice.trim() : cur.doubaoTtsVoice;
    const asrResource: string = this.asrResource.trim().length > 0 ? this.asrResource.trim() : cur.asrResourceId;
    await cfg.setDeepSeek(this.deepseekKey, dsBase);
    await cfg.setDoubaoFull(this.doubaoAppId, this.doubaoKey, asrWs, ttsWs, ttsVoice, asrResource);
    await cfg.setDoubaoTtsConfig(ttsWs, this.ttsCluster.trim(), this.tts3Model.trim());
    await cfg.setAsrBackend(this.asrBackend);
    await cfg.setAsrLanguage(this.asrLang);
    await cfg.setUnifiedDeepSeek(this.aiUnified);
    await cfg.setVision(this.visionBase, this.visionKey, this.visionModel);
    await cfg.setLocal(this.localBase, this.localChat, this.localEmbed);
    await cfg.setLocalKey(this.localKey);
    await cfg.setRenderService(this.renderUrl, this.renderKey);
    await cfg.setFace(this.faceBase.trim(), this.faceKey.trim());
    LocalModelClient.resetProbe();
    this.routes = ModelRouter.table();
    this.status = '已保存到本机';
    promptAction.showToast({ message: this.status });
    // 仅记录配置项名称，绝不记录密钥/令牌/密码等敏感值
    const ds: Record<string, Object> = {};
    ds['items'] = 'deepseek,doubao,tts,asr,vision,local,render,face';
    stepReporter.step('settings', 'config_saved', undefined, undefined, 'ok', ds);
  }

  // ===== 搜索 / 折叠分组辅助 =====
  private q(): string {
    return this.query.trim().toLowerCase();
  }

  private hit(keys: string[]): boolean {
    const q: string = this.q();
    if (q.length === 0) {
      return true;
    }
    for (let i: number = 0; i < keys.length; i++) {
      const k: string = keys[i].toLowerCase();
      if (k.indexOf(q) >= 0) {
        return true;
      }
      if (k.length >= 2 && q.indexOf(k) >= 0) {
        return true;
      }
    }
    return false;
  }

  /** 字段可见性：搜索为空全显；否则字段命中或所在分组标题命中即显示 */
  private vis(titleKeys: string[], fieldKeys: string[]): boolean {
    if (this.q().length === 0) {
      return true;
    }
    return this.hit(fieldKeys) || this.hit(titleKeys);
  }

  private groupVisible(id: string): boolean {
    if (id === 'common') {
      return this.hit(KEYS_COMMON);
    }
    if (id === 'ai') {
      return this.hit(KEYS_AI);
    }
    if (id === 'sync') {
      return this.hit(KEYS_SYNC);
    }
    if (id === 'perm') {
      return this.hit(KEYS_PERM);
    }
    return this.hit(KEYS_ADV);
  }

  private groupOpen(id: string): boolean {
    if (this.q().length > 0) {
      return this.groupVisible(id);
    }
    if (id === 'common') {
      return this.expandedCommon;
    }
    if (id === 'ai') {
      return this.expandedAi;
    }
    if (id === 'sync') {
      return this.expandedSync;
    }
    if (id === 'perm') {
      return this.expandedPerm;
    }
    return this.expandedAdvanced;
  }

  private toggleGroup(id: string): void {
    // 搜索态：分组展开由匹配结果决定，不清空 query、不改手动折叠状态
    if (this.q().length > 0) {
      return;
    }
    if (id === 'common') {
      this.expandedCommon = !this.expandedCommon;
    } else if (id === 'ai') {
      this.expandedAi = !this.expandedAi;
    } else if (id === 'sync') {
      this.expandedSync = !this.expandedSync;
    } else if (id === 'perm') {
      this.expandedPerm = !this.expandedPerm;
    } else {
      this.expandedAdvanced = !this.expandedAdvanced;
      this.advanced = this.expandedAdvanced;
    }
  }

  private anyGroupVisible(): boolean {
    return this.groupVisible('common') || this.groupVisible('ai') || this.groupVisible('sync') ||
      this.groupVisible('perm') || this.groupVisible('advanced');
  }

  private setPerm(source: string, action: string, value: boolean): void {
    const src: PermSource = source === 'voice' ? 'voice' : 'text';
    const act: PermAction = action === 'control' ? 'control' : (action === 'settings' ? 'settings' : 'meeting');
    commandPermissions.set(src, act, value);
    this.perm = commandPermissions.snapshot();
  }

  build() {
    Scroll(this.scroller) {
      Column({ space: 12 }) {
        Column() {
          PageHeader({ title: '设置', subtitle: '默认：DeepSeek 管文本/视觉/配音，豆包管实时转写' })
        }
        .alignItems(HorizontalAlign.Start)
        .width('100%')
        .margin({ top: 4 })

        // 顶部搜索框
        Row({ space: 8 }) {
          TextInput({ placeholder: '搜索设置项（密钥 / 令牌 / 音色 / 权限 / 本地模型…）', text: this.query })
            .fontSize(13)
            .height(42)
            .borderRadius(12)
            .backgroundColor(Theme.GLASS_CARD)
            .layoutWeight(1)
            .onChange((v: string): void => { this.query = v; })
          if (this.query.trim().length > 0) {
            Text('清除')
              .fontSize(11)
              .fontColor(Theme.QUANTUM_BLUE)
              .padding({ left: 10, right: 10, top: 7, bottom: 7 })
              .backgroundColor(Theme.GLASS_STRONG)
              .borderRadius(10)
              .border({ width: 1, color: Theme.GLASS_BORDER })
              .onClick((): void => { this.query = ''; })
          }
        }
        .width('100%')
        .margin({ top: 2 })

        if (this.query.trim().length === 0) {
          Text('默认只展开“常用”，点击分组标题展开其余设置；输入关键词自动筛选并展开匹配分组。')
            .fontSize(10)
            .fontColor(Theme.TEXT_TERTIARY)
            .lineHeight(15)
            .width('100%')
        }

        // ① 常用
        if (this.groupVisible('common')) {
          this.GroupHeader('common', '常用', this.groupOpen('common'))
          if (this.groupOpen('common')) {
            Column({ space: 10 }) {
              this.CommonBody()
            }
            .padding(12)
            .width('100%')
            .backgroundColor(Theme.GLASS_CARD)
            .borderRadius(16)
            .border({ width: 1, color: Theme.GLASS_BORDER })
          }
        }

        // ② DeepSeek 与豆包密钥/端点
        if (this.groupVisible('ai')) {
          this.GroupHeader('ai', 'DeepSeek 与豆包密钥 / 端点', this.groupOpen('ai'))
          if (this.groupOpen('ai')) {
            Column({ space: 10 }) {
              this.AiBody()
            }
            .padding(12)
            .width('100%')
            .backgroundColor(Theme.GLASS_CARD)
            .borderRadius(16)
            .border({ width: 1, color: Theme.GLASS_BORDER })
          }
        }

        // ③ 同步与令牌
        if (this.groupVisible('sync')) {
          this.GroupHeader('sync', '同步与令牌（犀照连接）', this.groupOpen('sync'))
          if (this.groupOpen('sync')) {
            Column({ space: 10 }) {
              this.SyncBody()
            }
            .padding(12)
            .width('100%')
            .backgroundColor(Theme.GLASS_CARD)
            .borderRadius(16)
            .border({ width: 1, color: Theme.GLASS_BORDER })
          }
        }

        // ④ 交互权限
        if (this.groupVisible('perm')) {
          this.GroupHeader('perm', '交互权限', this.groupOpen('perm'))
          if (this.groupOpen('perm')) {
            Column({ space: 10 }) {
              this.PermBody()
            }
            .padding(12)
            .width('100%')
            .backgroundColor(Theme.GLASS_CARD)
            .borderRadius(16)
            .border({ width: 1, color: Theme.GLASS_BORDER })
          }
        }

        // ⑤ 高级
        if (this.groupVisible('advanced')) {
          this.GroupHeader('advanced', '高级设置', this.groupOpen('advanced'))
          if (this.groupOpen('advanced')) {
            Column({ space: 12 }) {
              this.Advanced()
            }
            .padding(12)
            .width('100%')
            .backgroundColor(Theme.GLASS_CARD)
            .borderRadius(16)
            .border({ width: 1, color: Theme.GLASS_BORDER })
          }
        }

        if (!this.anyGroupVisible()) {
          Text(`未找到与“${this.query.trim()}”匹配的设置项`)
            .fontSize(12)
            .fontColor(Theme.TEXT_TERTIARY)
            .padding({ top: 18, bottom: 18 })
            .width('100%')
            .textAlign(TextAlign.Center)
        }
      }
      .padding(14)
      .width('100%')
    }
    .width('100%')
    .height('100%')
    .backgroundColor(Theme.BG_DEEP)
    .scrollBar(BarState.Off)
  }

  @Builder
  GroupHeader(id: string, title: string, open: boolean) {
    Row({ space: 6 }) {
      Text(title)
        .fontSize(13)
        .fontWeight(FontWeight.Medium)
        .fontColor(this.q().length > 0 ? Theme.QUANTUM_BLUE : Theme.TEXT_PRIMARY)
      if (this.q().length > 0) {
        Text('匹配')
          .fontSize(9)
          .fontColor(Theme.QUANTUM_BLUE)
          .padding({ left: 5, right: 5, top: 1, bottom: 1 })
          .backgroundColor(Theme.HALO_BLUE)
          .borderRadius(6)
      }
      Blank()
      Text(open ? '收起 ▴' : '展开 ▾')
        .fontSize(11)
        .fontColor(Theme.TEXT_TERTIARY)
    }
    .width('100%')
    .padding({ left: 12, right: 12, top: 10, bottom: 10 })
    .backgroundColor(Theme.GLASS_STRONG)
    .borderRadius(12)
    .border({ width: 1, color: Theme.GLASS_BORDER })
    .onClick((): void => { this.toggleGroup(id); })
  }

  @Builder
  CommonBody() {
    Column({ space: 10 }) {
      if (this.vis(TITLE_COMMON, ['ai', '开关', '统一', '路由', '模型'])) {
        Row({ space: 8 }) {
          Column({ space: 2 }) {
            Text('统一 AI（DeepSeek 优先）')
              .fontSize(12)
              .fontColor(Theme.TEXT_PRIMARY)
            Text('开启后文本 / 视觉 / 配音优先走 DeepSeek；关闭则按模型路由表分配')
              .fontSize(10)
              .fontColor(Theme.TEXT_TERTIARY)
              .lineHeight(14)
          }
          .alignItems(HorizontalAlign.Start)
          .layoutWeight(1)
          Toggle({ type: ToggleType.Switch, isOn: this.aiUnified })
            .selectedColor(Theme.QUANTUM_BLUE)
            .onChange((on: boolean): void => { this.aiUnified = on; })
        }
        .width('100%')
      }

      if (this.vis(TITLE_COMMON, ['音色', '配音', 'tts', 'voice', '豆包'])) {
        Text('全双工实时语音兼容音色（豆包）')
          .fontSize(11)
          .fontColor(Theme.TEXT_SECONDARY)
          .width('100%')
        TextInput({ placeholder: '音色标识（全双工默认 jupiter，兼容保留）', text: this.ttsVoice })
          .fontSize(13).height(44).borderRadius(12).backgroundColor(Theme.GLASS_STRONG).width('100%')
          .onChange((v: string): void => { this.ttsVoice = v; })
      }

      if (this.vis(TITLE_COMMON, ['语音后端', '实时转写', '转写', '后端', '识别'])) {
        Text('实时转写后端')
          .fontSize(11)
          .fontColor(Theme.TEXT_SECONDARY)
          .width('100%')
        Row({ space: 8 }) {
          this.AsrChip('豆包实时', 'auto', '逐字上屏、最准')
          this.AsrChip('DeepSeek 分段', 'deepseek', '3 秒一句、一把 Key')
          Blank()
        }
        .width('100%')
        Text(this.asrBackend === 'auto'
          ? '当前：豆包实时。未配置/断网/连接失败自动回退 DeepSeek 或端侧 CoreSpeech。'
          : '当前：DeepSeek 分段。官方非流式，约 3 秒出整句。')
          .fontSize(10)
          .fontColor(Theme.TEXT_TERTIARY)
          .width('100%')
      }

      if (this.vis(TITLE_COMMON, ['端侧', '引擎', 'core', '检测', '离线'])) {
        Row({ space: 8 }) {
          Circle()
            .width(7)
            .height(7)
            .fill(this.coreReady ? Theme.SUCCESS : Theme.TEXT_TERTIARY)
          Text(this.coreReady ? '端侧引擎（Core Speech Kit）：已就绪' : '端侧引擎（Core Speech Kit）：未就绪')
            .fontSize(11)
            .fontColor(this.coreReady ? Theme.SUCCESS : Theme.TEXT_SECONDARY)
            .layoutWeight(1)
          Text('检测端侧引擎')
            .fontSize(10)
            .fontColor(Theme.QUANTUM_BLUE)
            .padding({ left: 8, right: 8, top: 4, bottom: 4 })
            .backgroundColor(Theme.GLASS_STRONG)
            .borderRadius(8)
            .onClick(async (): Promise<void> => {
              this.coreMsg = '检测中…';
              const res: CoreProbeResult = await speechAdapter.probeCoreEngineDetail();
              this.coreReady = res.ready;
              const langText: string = res.languages.length > 0 ? res.languages.join(',') : '无';
              const errText: string = res.error.length > 0 ? `；错误：${res.error}` : '';
              this.coreMsg = `canIUse=${res.canUse ? '支持' : '不支持'}；引擎创建=${res.engineCreated ? '成功' : '失败'}；` +
                `离线 zh-CN=${res.supportsZhOffline ? '支持' : '不支持'}（语言：${langText}）${errText}`;
              promptAction.showToast({ message: res.ready ? '端侧引擎已就绪' : '端侧引擎不可用' });
            })
        }
        .width('100%')
        if (this.coreMsg.length > 0) {
          Text(this.coreMsg)
            .fontSize(10)
            .fontColor(this.coreReady ? Theme.SUCCESS : Theme.TEXT_TERTIARY)
            .width('100%')
        }
      }

      if (this.vis(TITLE_COMMON, ['省电', '低端', '性能'])) {
        Column({ space: 4 }) {
          Row({ space: 8 }) {
            Column({ space: 2 }) {
              Text('省电/低端机模式')
                .fontSize(12)
                .fontColor(Theme.TEXT_PRIMARY)
              Text('开启后：图片质量分析降采样 128px（默认 200）、JPEG 质量 65、编码最长边≤1600、降低 3D 扫描状态刷新与亮度采样；状态随采集 meta 记录')
                .fontSize(10)
                .fontColor(Theme.TEXT_TERTIARY)
                .lineHeight(14)
            }
            .alignItems(HorizontalAlign.Start)
            .layoutWeight(1)
            Toggle({ type: ToggleType.Switch, isOn: this.lowModeOn })
              .selectedColor(Theme.QUANTUM_BLUE)
              .onChange((on: boolean): void => { void this.toggleLowMode(on); })
          }.width('100%')
          if (this.perfSuggestion.length > 0) {
            Text(`自动建议：${this.perfSuggestion}`)
              .fontSize(10)
              .fontColor(Theme.TEXT_SECONDARY)
              .width('100%')
          }
          if (this.perfStateText.length > 0) {
            Text(`当前状态：${this.perfStateText}`)
              .fontSize(10)
              .fontColor(Theme.TEXT_TERTIARY)
              .width('100%')
          }
        }.width('100%')
      }

      if (this.vis(TITLE_COMMON, ['exif', 'gps', '定位', '隐私', '剥离', '图片'])) {
        Column({ space: 4 }) {
          Row({ space: 8 }) {
            Column({ space: 2 }) {
              Text('上传前剥离图片 EXIF/GPS（默认开）')
                .fontSize(12)
                .fontColor(Theme.TEXT_PRIMARY)
              Text('开启后，上传图片前重新解码编码为无元数据 JPEG 副本再上传（meta 记录 exif_stripped=true 与检测结果）；原图保留在沙箱。关闭则直传原图（可能含相机定位 EXIF）')
                .fontSize(10)
                .fontColor(Theme.TEXT_TERTIARY)
                .lineHeight(14)
            }
            .alignItems(HorizontalAlign.Start)
            .layoutWeight(1)
            Toggle({ type: ToggleType.Switch, isOn: this.exifStripOn })
              .selectedColor(Theme.QUANTUM_BLUE)
              .onChange((on: boolean): void => { void this.toggleExifStrip(on); })
          }.width('100%')
        }.width('100%')
      }

      if (this.vis(TITLE_COMMON, ['保存', '应用'])) {
        Button('保存')
          .width('100%')
          .height(46)
          .type(ButtonType.Capsule)
          .fontColor('#FFFFFF')
          .backgroundColor(Theme.QUANTUM_BLUE)
          .shadow({ radius: 18, color: Theme.SHADOW_STRONG, offsetY: 8 })
          .onClick((): void => { this.save(); })
        if (this.status.length > 0) {
          Text(this.status).fontSize(12).fontColor(Theme.SUCCESS)
        }
      }
    }
    .width('100%')
  }

  @Builder
  AiBody() {
    Column({ space: 10 }) {
      if (this.vis(TITLE_AI, ['deepseek', 'key', '密钥', '文本', 'api'])) {
        this.Group('DeepSeek API')
        Text('文本、视觉理解、配音合成默认走这里，只填 Key 即可。')
          .fontSize(11)
          .fontColor(Theme.TEXT_SECONDARY)
          .width('100%')
        TextInput({ placeholder: 'DeepSeek API Key（sk-…）', text: this.deepseekKey })
          .fontSize(13).height(44).borderRadius(12).backgroundColor(Theme.GLASS_STRONG).width('100%')
          .onChange((v: string): void => { this.deepseekKey = v; })
      }
      if (this.vis(TITLE_AI, ['deepseek', '端点', '地址', 'base', 'url', 'api'])) {
        Text('DeepSeek 端点（默认 https://api.deepseek.com）')
          .fontSize(10).fontColor(Theme.TEXT_TERTIARY)
        TextInput({ placeholder: 'https://api.deepseek.com', text: this.deepseekBase })
          .fontSize(13).height(44).borderRadius(12).backgroundColor(Theme.GLASS_STRONG).width('100%')
          .onChange((v: string): void => { this.deepseekBase = v; })
      }

      if (this.vis(TITLE_AI, ['豆包', 'appid', '应用', '密钥', 'key', 'token'])) {
        this.Group('豆包语音')
        Text('实时转写默认走豆包流式，只需 AppId + AccessToken。')
          .fontSize(11)
          .fontColor(Theme.TEXT_SECONDARY)
          .width('100%')
        TextInput({ placeholder: '豆包 AppId', text: this.doubaoAppId })
          .fontSize(13).height(44).borderRadius(12).backgroundColor(Theme.GLASS_STRONG).width('100%')
          .onChange((v: string): void => { this.doubaoAppId = v; })
        TextInput({ placeholder: '豆包 AccessToken', text: this.doubaoKey })
          .fontSize(13).height(44).borderRadius(12).backgroundColor(Theme.GLASS_STRONG).width('100%')
          .onChange((v: string): void => { this.doubaoKey = v; })
      }
      if (this.vis(TITLE_AI, ['识别语言', '语言', '方言', 'lang', 'zh-cn', '豆包', 'asr'])) {
        TextInput({ placeholder: '识别语言/方言代码（默认 zh-CN）', text: this.asrLang })
          .fontSize(13).height(44).borderRadius(12).backgroundColor(Theme.GLASS_STRONG).width('100%')
          .onChange((v: string): void => { this.asrLang = v; })
        Text('威海话等方言需先在火山引擎开通「方言/多口音」大模型资源，并把对应语言代码或资源填到此处，否则仍按普通话识别。')
          .fontSize(10).fontColor(Theme.TEXT_TERTIARY).lineHeight(15).width('100%')
      }
      if (this.vis(TITLE_AI, ['豆包', 'asr', 'ws', '端点', '地址', 'websocket'])) {
        Text('豆包 ASR WebSocket 端点')
          .fontSize(10).fontColor(Theme.TEXT_TERTIARY)
        TextInput({ placeholder: 'wss://openspeech.bytedance.com/api/v3/sauc/bigmodel', text: this.asrWs })
          .fontSize(13).height(44).borderRadius(12).backgroundColor(Theme.GLASS_STRONG).width('100%')
          .onChange((v: string): void => { this.asrWs = v; })
      }
      if (this.vis(TITLE_AI, ['豆包', 'tts', 'ws', '端点', '地址'])) {
        Text('豆包语音兼容端点（全双工走 Seeduplex，不填亦可）')
          .fontSize(10).fontColor(Theme.TEXT_TERTIARY)
        TextInput({ placeholder: 'https://openspeech.bytedance.com/api/v1/tts', text: this.ttsWs })
          .fontSize(13).height(44).borderRadius(12).backgroundColor(Theme.GLASS_STRONG).width('100%')
          .onChange((v: string): void => { this.ttsWs = v; })
      }
    }
    .width('100%')
  }

  @Builder
  SyncBody() {
    Column({ space: 10 }) {
      if (this.vis(TITLE_SYNC, ['同步', '令牌', 'token', 'agent', '状态', '已配置'])) {
        Row({ space: 6 }) {
          Circle()
            .width(7)
            .height(7)
            .fill(this.agentTokenSaved ? Theme.SUCCESS : Theme.WARNING)
          Text(`桌面同步令牌：${this.agentTokenSaved ? '已配置' : '未配置'}`)
            .fontSize(11)
            .fontColor(this.agentTokenSaved ? Theme.SUCCESS : Theme.WARNING)
          Blank()
          Text(this.agentBase.length > 0 ? this.agentBase : '未配置地址')
            .fontSize(9)
            .fontColor(Theme.TEXT_TERTIARY)
            .maxLines(1)
            .textOverflow({ overflow: TextOverflow.Ellipsis })
            .constraintSize({ maxWidth: 170 })
        }
        .width('100%')
        Text('这里是闻简唯一需要填写犀照地址与同步令牌的地方：同步队列、会议/纪要、现场标注、扫描回传、三维重建、智能提示、时间同步等全部共用此配置；入库(8767)/同步(8765)/声纹(8768)端口按所填主机自动推导。桌面令牌可在桌面犀照「设置」查看。')
          .fontSize(10)
          .fontColor(Theme.TEXT_TERTIARY)
          .lineHeight(15)
          .width('100%')
        Row({ space: 8 }) {
          Text(`时间同步：${this.timeOffsetText.length > 0 ? this.timeOffsetText : timeSync.timeOffsetText()}`)
            .fontSize(11)
            .fontColor(this.timeOffsetLarge ? Theme.WARNING : Theme.TEXT_SECONDARY)
            .layoutWeight(1)
          Text(this.timeSyncBusy ? '同步中…' : '刷新同步')
            .fontSize(11)
            .fontColor(Theme.QUANTUM_BLUE)
            .onClick((): void => { void this.syncTimeNow(); })
        }
        .width('100%')
        if (this.timeOffsetLarge) {
          Text('本机与服务器时间偏差超过 2000 ms，建议检查设备时间；仍可正常采集。')
            .fontSize(10)
            .fontColor(Theme.WARNING)
            .width('100%')
        }
      }
      if (this.vis(TITLE_SYNC, ['提示', '推送', '通知', '智能提示', 'presence', 'push', '同步'])) {
        Row({ space: 8 }) {
          Column({ space: 2 }) {
            Text('接收犀照智能提示')
              .fontSize(12)
              .fontColor(Theme.TEXT_PRIMARY)
            Text('关闭后不轮询、不显示提示角标与横幅')
              .fontSize(10)
              .fontColor(Theme.TEXT_TERTIARY)
              .lineHeight(14)
          }
          .alignItems(HorizontalAlign.Start)
          .layoutWeight(1)
          Toggle({ type: ToggleType.Switch, isOn: this.pushEnabled })
            .selectedColor(Theme.QUANTUM_BLUE)
            .onChange((on: boolean): void => {
              this.pushEnabled = on;
              void presenceSettings.setEnabled(on);
            })
        }
        .width('100%')
      }
      if (this.vis(TITLE_SYNC, ['勿扰', '仅角标', '提示', '推送', '通知', 'presence', 'push', '同步'])) {
        Row({ space: 8 }) {
          Column({ space: 2 }) {
            Text('勿扰 / 仅角标')
              .fontSize(12)
              .fontColor(Theme.TEXT_PRIMARY)
            Text('开启后只累计未读角标，不显示任何横幅（录制/扫描/采集期间低优先级提示默认仅角标）')
              .fontSize(10)
              .fontColor(Theme.TEXT_TERTIARY)
              .lineHeight(14)
          }
          .alignItems(HorizontalAlign.Start)
          .layoutWeight(1)
          Toggle({ type: ToggleType.Switch, isOn: this.pushDnd })
            .selectedColor(Theme.QUANTUM_BLUE)
            .onChange((on: boolean): void => {
              this.pushDnd = on;
              void presenceSettings.setDnd(on);
            })
        }
        .width('100%')
      }
      if (this.vis(TITLE_SYNC, ['地址', 'ip', '主机', '端口', '8766', 'agent', '同步'])) {
        Text('犀照桌面地址（同步 / 入库 / 声纹端口按此主机自动推导）')
          .fontSize(10).fontColor(Theme.TEXT_TERTIARY)
        TextInput({ placeholder: '例如 http://192.168.200.6:8766', text: this.agentBaseInput })
          .fontSize(13).height(44).borderRadius(12).backgroundColor(Theme.GLASS_STRONG).width('100%')
          .onChange((v: string): void => { this.agentBaseInput = v; })
      }
      if (this.vis(TITLE_SYNC, ['同步', '令牌', 'token', 'x-sync-token'])) {
        TextInput({ placeholder: 'X-Sync-Token（桌面犀照「设置」中查看）', text: this.agentTokenInput })
          .fontSize(13).height(44).borderRadius(12).backgroundColor(Theme.GLASS_STRONG).width('100%')
          .type(InputType.Password)
          .onChange((v: string): void => { this.agentTokenInput = v; })
      }
      if (this.vis(TITLE_SYNC, ['保存', '保存令牌', '保存连接', '令牌', 'token', '地址'])) {
        Button('保存连接设置')
          .width('100%')
          .height(40)
          .type(ButtonType.Capsule)
          .fontSize(12)
          .fontColor(Theme.QUANTUM_BLUE)
          .backgroundColor(Theme.GLASS_STRONG)
          .border({ width: 1, color: Theme.GLASS_BORDER })
          .onClick((): void => { this.saveAgentConn(); })
        if (this.agentSaveMsg.length > 0) {
          Text(this.agentSaveMsg).fontSize(11).fontColor(Theme.SUCCESS)
        }
      }
      if (this.vis(TITLE_SYNC, ['鉴权', '失败', '401', '令牌', 'token', '同步'])) {
        if (this.agentAuthError) {
          Text('犀照连接校验失败：请在 设置→同步与令牌 核对桌面地址与 X-Sync-Token（与桌面犀照「设置」一致）')
            .fontSize(11)
            .fontColor(Theme.WARNING)
            .width('100%')
            .padding(10)
            .backgroundColor('rgba(245,158,11,0.12)')
            .borderRadius(10)
            .lineHeight(16)
        }
        if (this.agentBase.trim().toLowerCase().startsWith('http://')) {
          Text('当前为明文 HTTP 局域网连接，正式部署建议配置 X-Sync-Token 或 HTTPS')
            .fontSize(10)
            .fontColor(Theme.WARNING)
            .width('100%')
            .lineHeight(15)
        }
        if (this.agentQueueCount > 0) {
          Text(`同步队列待处理 ${this.agentQueueCount} 条${this.agentFailedCount > 0 ? `（失败 ${this.agentFailedCount} 条）` : ''}`)
            .fontSize(10)
            .fontColor(this.agentFailedCount > 0 ? Theme.WARNING : Theme.TEXT_SECONDARY)
            .width('100%')
        }
      }
    }
    .width('100%')
  }

  @Builder
  PermBody() {
    Column({ space: 8 }) {
      if (this.vis(TITLE_PERM, ['权限', '交互', '说明', '状态'])) {
        Text('语音 / 文字两个来源分别控制三类能力，默认全部开启；修改后立即持久化到本机（xh_perm）。语音说“关闭语音设置权限”等也会同步更新此处。')
          .fontSize(10)
          .fontColor(Theme.TEXT_TERTIARY)
          .lineHeight(15)
          .width('100%')
      }
      if (this.vis(TITLE_PERM, ['语音', '权限', '打开', '切换', '修改设置', '会议'])) {
        this.PermSourceBlock('voice', '语音来源', this.perm.voiceControl, this.perm.voiceSettings, this.perm.voiceMeeting)
      }
      if (this.vis(TITLE_PERM, ['文字', '权限', '打开', '切换', '修改设置', '会议'])) {
        this.PermSourceBlock('text', '文字来源', this.perm.textControl, this.perm.textSettings, this.perm.textMeeting)
      }
    }
    .width('100%')
  }

  @Builder
  PermSourceBlock(source: string, title: string, ctrl: boolean, settings: boolean, meeting: boolean) {
    Column({ space: 6 }) {
      Text(title)
        .fontSize(12)
        .fontWeight(FontWeight.Medium)
        .fontColor(Theme.TEXT_PRIMARY)
        .width('100%')
      this.PermRow(source, 'control', '打开 / 切换功能', ctrl)
      this.PermRow(source, 'settings', '修改设置', settings)
      this.PermRow(source, 'meeting', '执行会议操作', meeting)
    }
    .padding(10)
    .width('100%')
    .backgroundColor(Theme.GLASS_STRONG)
    .borderRadius(12)
    .border({ width: 1, color: Theme.GLASS_BORDER })
  }

  @Builder
  PermRow(source: string, action: string, label: string, on: boolean) {
    Row({ space: 8 }) {
      Text(label)
        .fontSize(12)
        .fontColor(Theme.TEXT_PRIMARY)
        .layoutWeight(1)
      Text(on ? '已开启' : '已关闭')
        .fontSize(10)
        .fontColor(on ? Theme.SUCCESS : Theme.ERROR)
      Toggle({ type: ToggleType.Switch, isOn: on })
        .selectedColor(Theme.QUANTUM_BLUE)
        .onChange((v: boolean): void => { this.setPerm(source, action, v); })
    }
    .width('100%')
  }

  @Builder
  AsrChip(label: string, value: string, hint: string) {
    Column({ space: 1 }) {
      Text(label)
        .fontSize(12)
        .fontWeight(this.asrBackend === value ? FontWeight.Medium : FontWeight.Normal)
        .fontColor(this.asrBackend === value ? '#FFFFFF' : Theme.TEXT_PRIMARY)
      Text(hint)
        .fontSize(9)
        .fontColor(this.asrBackend === value ? 'rgba(255,255,255,0.8)' : Theme.TEXT_TERTIARY)
    }
    .padding({ left: 12, right: 12, top: 7, bottom: 7 })
    .backgroundColor(this.asrBackend === value ? Theme.QUANTUM_BLUE : Theme.GLASS_STRONG)
    .borderRadius(12)
    .border({ width: 1, color: this.asrBackend === value ? Theme.QUANTUM_BLUE : Theme.GLASS_BORDER })
    .onClick(async (): Promise<void> => {
      this.asrBackend = value;
      await ApiConfig.getInstance().setAsrBackend(value);
      this.routes = ModelRouter.table();
    })
  }

  @Builder
  LocalPreset(label: string, base: string, model: string) {
    Text(label)
      .fontSize(10)
      .fontColor(Theme.TEXT_SECONDARY)
      .padding({ left: 8, right: 8, top: 5, bottom: 5 })
      .backgroundColor(Theme.GLASS_STRONG)
      .borderRadius(9)
      .border({ width: 1, color: Theme.GLASS_BORDER })
      .onClick((): void => {
        this.localBase = base;
        if (model.length > 0) {
          this.localChat = model;
        }
      })
  }

  @Builder
  Group(title: string) {
    Text(title)
      .fontSize(12)
      .fontWeight(FontWeight.Medium)
      .fontColor(Theme.TEXT_TERTIARY)
      .width('100%')
      .margin({ top: 4 })
  }

  @Builder
  Advanced() {
    Column({ space: 12 }) {
      if (this.vis(TITLE_ADV, ['本地', '模型', 'ollama', 'vllm', 'lm studio', 'localai', '局域网', '探测'])) {
        this.Group('本地模型（局域网 / 专网，无需云端 Key）')
        Text('支持 Ollama、vLLM、LM Studio、LocalAI 等 OpenAI 兼容服务。地址填部署机器的局域网 IP 和端口，不要填 127.0.0.1（除非同机）。')
          .fontSize(10)
          .fontColor(Theme.TEXT_SECONDARY)
          .lineHeight(15)
          .width('100%')
        Row({ space: 6 }) {
          this.LocalPreset('本机', 'http://127.0.0.1:11434/v1', 'qwen3.5:9b')
          this.LocalPreset('局域网 Ollama', 'http://192.168.1.10:11434/v1', 'qwen3.5:9b')
          this.LocalPreset('vLLM', 'http://192.168.1.10:8000/v1', '')
          this.LocalPreset('LM Studio', 'http://192.168.1.10:1234/v1', '')
          Blank()
        }
        .width('100%')
        TextInput({ placeholder: '本地地址（http://127.0.0.1:11434/v1）', text: this.localBase })
          .fontSize(12).height(40).borderRadius(10).backgroundColor(Theme.GLASS_STRONG).width('100%')
          .onChange((v: string): void => { this.localBase = v; })
        TextInput({ placeholder: '生成模型（qwen3.5:9b）', text: this.localChat })
          .fontSize(12).height(40).borderRadius(10).backgroundColor(Theme.GLASS_STRONG).width('100%')
          .onChange((v: string): void => { this.localChat = v; })
        TextInput({ placeholder: '服务 API Key（没有就留空）', text: this.localKey })
          .fontSize(12).height(40).borderRadius(10).backgroundColor(Theme.GLASS_STRONG).width('100%')
          .onChange((v: string): void => { this.localKey = v; })
        TextInput({ placeholder: '向量模型（bge-m3）', text: this.localEmbed })
          .fontSize(12).height(40).borderRadius(10).backgroundColor(Theme.GLASS_STRONG).width('100%')
          .onChange((v: string): void => { this.localEmbed = v; })
        Button('探测本地模型')
          .type(ButtonType.Capsule)
          .fontSize(11)
          .fontColor(Theme.QUANTUM_BLUE)
          .backgroundColor(Theme.GLASS_STRONG)
          .border({ width: 1, color: Theme.GLASS_BORDER })
          .onClick(async (): Promise<void> => {
            await ApiConfig.getInstance().setLocal(this.localBase, this.localChat, this.localEmbed);
            LocalModelClient.resetProbe();
            const models: string[] = await LocalModelClient.listModels();
            if (models.length === 0) {
              this.status = await LocalModelClient.diagnose();
              promptAction.showToast({ message: '未能读取本地模型，详情见下方' });
              return;
            }
            const picked: string[] = LocalModelClient.pickModels(models);
            this.localChat = picked[0];
            this.localEmbed = picked[1];
            await ApiConfig.getInstance().setLocal(this.localBase, this.localChat, this.localEmbed);
            this.routes = ModelRouter.table();
            this.status = `已匹配 ${this.localChat} / ${this.localEmbed}`;
          })
      }

      if (this.vis(TITLE_ADV, ['视觉', 'vision', '覆盖'])) {
        this.Group('视觉覆盖（不填则用 DeepSeek）')
        TextInput({ placeholder: '视觉地址（留空 = DeepSeek）', text: this.visionBase })
          .fontSize(12).height(40).borderRadius(10).backgroundColor(Theme.GLASS_STRONG).width('100%')
          .onChange((v: string): void => { this.visionBase = v; })
        TextInput({ placeholder: '视觉 Key', text: this.visionKey })
          .fontSize(12).height(40).borderRadius(10).backgroundColor(Theme.GLASS_STRONG).width('100%')
          .onChange((v: string): void => { this.visionKey = v; })
        TextInput({ placeholder: '视觉模型（deepseek-flash / ep-xxx）', text: this.visionModel })
          .fontSize(12).height(40).borderRadius(10).backgroundColor(Theme.GLASS_STRONG).width('100%')
          .onChange((v: string): void => { this.visionModel = v; })
      }

      if (this.vis(TITLE_ADV, ['视频', 'render', '生成', 'api'])) {
        this.Group('视频生成（可选）')
        TextInput({ placeholder: '视频 API 地址（不填仅分镜）', text: this.renderUrl })
          .fontSize(12).height(40).borderRadius(10).backgroundColor(Theme.GLASS_STRONG).width('100%')
          .onChange((v: string): void => { this.renderUrl = v; })
        TextInput({ placeholder: '视频 API Key', text: this.renderKey })
          .fontSize(12).height(40).borderRadius(10).backgroundColor(Theme.GLASS_STRONG).width('100%')
          .onChange((v: string): void => { this.renderKey = v; })
      }

      if (this.vis(TITLE_ADV, ['asr', 'resource', '资源', '端点', 'tts', 'tts3', '集群', 'cluster', '模型', '豆包'])) {
        this.Group('豆包 ASR 资源 / 全双工实时语音兼容配置')
        TextInput({ placeholder: 'ASR 资源 ID（默认 volc.bigasr.sauc.duration）', text: this.asrResource })
          .fontSize(12).height(40).borderRadius(10).backgroundColor(Theme.GLASS_STRONG).width('100%')
          .onChange((v: string): void => { this.asrResource = v; })
        TextInput({ placeholder: '语音兼容集群（全双工无需填写）', text: this.ttsCluster })
          .fontSize(12).height(40).borderRadius(10).backgroundColor(Theme.GLASS_STRONG).width('100%')
          .onChange((v: string): void => { this.ttsCluster = v; })
        TextInput({ placeholder: '语音兼容模型（全双工无需填写）', text: this.tts3Model })
          .fontSize(12).height(40).borderRadius(10).backgroundColor(Theme.GLASS_STRONG).width('100%')
          .onChange((v: string): void => { this.tts3Model = v; })
      }

      if (this.vis(TITLE_ADV, ['人脸', 'face', '识别', '服务'])) {
        this.Group('人脸识别服务（从犀照同步或手填）')
        TextInput({ placeholder: '人脸服务地址', text: this.faceBase })
          .fontSize(12).height(40).borderRadius(10).backgroundColor(Theme.GLASS_STRONG).width('100%')
          .onChange((v: string): void => { this.faceBase = v; })
        TextInput({ placeholder: '人脸服务 Key', text: this.faceKey })
          .fontSize(12).height(40).borderRadius(10).backgroundColor(Theme.GLASS_STRONG).width('100%')
          .onChange((v: string): void => { this.faceKey = v; })
      }

      if (this.vis(TITLE_ADV, ['测试', 'deepseek', '连接', '相机', '自检', '诊断', 'camera'])) {
        Row({ space: 8 }) {
          Button('测试 DeepSeek')
            .type(ButtonType.Capsule)
            .fontSize(11)
            .fontColor(Theme.QUANTUM_BLUE)
            .backgroundColor(Theme.GLASS_STRONG)
            .border({ width: 1, color: Theme.GLASS_BORDER })
            .onClick(async (): Promise<void> => {
              try {
                const curDsBase: string = ApiConfig.getInstance().get().deepseekBase;
                const testBase: string = curDsBase.trim().length > 0 ? curDsBase : 'https://api.deepseek.com';
                await ApiConfig.getInstance().setDeepSeek(this.deepseekKey, testBase);
                const msgs: ChatMessage[] = [{ role: 'user', content: '只回复 ok' }];
                const r: string = await DeepSeekAdapter.getInstance().chat(msgs);
                this.status = r.length > 0 ? 'DeepSeek 连接正常' : 'DeepSeek 无响应';
              } catch (e) {
                this.status = `DeepSeek 失败：${JSON.stringify(e)}`;
              }
            })
          Button('相机自检')
            .type(ButtonType.Capsule)
            .fontSize(11)
            .fontColor(Theme.ACCENT_PURPLE)
            .backgroundColor(Theme.GLASS_STRONG)
            .border({ width: 1, color: Theme.GLASS_BORDER })
            .onClick(async (): Promise<void> => {
              const ctx: common.UIAbilityContext = getContext(this) as common.UIAbilityContext;
              this.diag = await CameraDiagnostics.run(ctx);
            })
          Blank()
        }
        .width('100%')
      }

      if (this.vis(TITLE_ADV, ['相机', '自检', '诊断', 'camera']) && this.diag.length > 0) {
        Row() {
          Text('相机自检结果').fontSize(10).fontColor(Theme.TEXT_TERTIARY).layoutWeight(1)
          Text('复制')
            .fontSize(10)
            .fontColor(Theme.QUANTUM_BLUE)
            .onClick((): void => { Clipboard.copy(this.diag); })
        }
        .width('100%')
        Text(this.diag)
          .fontSize(10)
          .fontColor(Theme.TEXT_SECONDARY)
          .lineHeight(16)
          .width('100%')
          .padding(10)
          .backgroundColor(Theme.GLASS_STRONG)
          .borderRadius(10)
      }

      if (this.vis(TITLE_ADV, ['路由', 'routing', '模型'])) {
        this.Group('模型路由')
        ForEach(this.routes, (r: RouteDecision) => {
          Row({ space: 8 }) {
            Text(r.task)
              .fontSize(10)
              .fontColor(Theme.TEXT_SECONDARY)
              .width(60)
              .maxLines(1)
              .textOverflow({ overflow: TextOverflow.Ellipsis })
            Text(r.provider)
              .fontSize(11)
              .fontColor(Theme.TEXT_PRIMARY)
              .layoutWeight(1)
              .maxLines(1)
              .textOverflow({ overflow: TextOverflow.Ellipsis })
            Text(r.onDevice ? '端侧' : '云端')
              .fontSize(9)
              .fontColor(r.onDevice ? Theme.SUCCESS : Theme.QUANTUM_BLUE)
          }
          .width('100%')
          .padding({ top: 4, bottom: 4 })
        }, (r: RouteDecision) => r.task)
      }

      if (this.vis(TITLE_ADV, ['合规', '隐私', '协议', '说明', '撤回', '用户协议'])) {
        this.Group('合规与隐私')
        Row({ space: 8 }) {
          Text('隐私政策')
            .fontSize(11).fontColor(Theme.QUANTUM_BLUE)
            .padding({ left: 10, right: 10, top: 6, bottom: 6 })
            .backgroundColor(Theme.GLASS_STRONG).borderRadius(10)
            .onClick((): void => { eventBus.emit(Topics.SHOW_LEGAL, { type: 0 }); })
          Text('用户协议')
            .fontSize(11).fontColor(Theme.QUANTUM_BLUE)
            .padding({ left: 10, right: 10, top: 6, bottom: 6 })
            .backgroundColor(Theme.GLASS_STRONG).borderRadius(10)
            .onClick((): void => { eventBus.emit(Topics.SHOW_LEGAL, { type: 1 }); })
          Text('权限说明')
            .fontSize(11).fontColor(Theme.QUANTUM_BLUE)
            .padding({ left: 10, right: 10, top: 6, bottom: 6 })
            .backgroundColor(Theme.GLASS_STRONG).borderRadius(10)
            .onClick((): void => { eventBus.emit(Topics.SHOW_LEGAL, { type: 2 }); })
          Blank()
        }
        .width('100%')
        Text('撤回同意后，下次启动需要重新阅读并同意隐私政策。')
          .fontSize(10).fontColor(Theme.TEXT_TERTIARY).width('100%')
        Text('撤回隐私同意')
          .fontSize(11).fontColor(Theme.ERROR)
          .padding({ left: 10, right: 10, top: 6, bottom: 6 })
          .backgroundColor('rgba(239,68,68,0.08)').borderRadius(10)
          .onClick(async (): Promise<void> => {
            const ctx: common.UIAbilityContext = getContext(this) as common.UIAbilityContext;
            await Compliance.withdraw(ctx);
            promptAction.showToast({ message: '已撤回同意，下次启动需重新同意' });
          })
      }
    }
    .width('100%')
  }
}
