// 闻简 · 手持端与桌面犀照 Agent 的实时直连页。
// 全部交互走真实 HTTP：聊天、1 秒事件轮询、案件概要与系统相机拍照后的视觉分析。
// 未配置服务时明确停用并提示；任何失败只展示后端/网络真实原因，绝不生成本地模拟内容。
import { common } from '@kit.AbilityKit';
import { camera, cameraPicker } from '@kit.CameraKit';
import { promptAction } from '@kit.ArkUI';
import { preferences } from '@kit.ArkData';
import { Theme } from '../theme/Theme';
import { PageHeader } from '../components/PageHeader';
import { Motion } from '../theme/Animations';
import { agentClient } from './AgentClient';
import { agentRepo } from './AgentRepository';
import { NAV_TAB_SETTINGS } from '../common/PresenceLogic';
import { apiConfigSync } from './ApiConfigSync';
import { syncQueue } from '../data/SyncQueue';
import { EncryptUtil } from '../data/EncryptUtil';
import { uploadService, AgentPickedUpload } from './UploadService';
import { stepReporter, refs1 } from '../common/StepReporter';
import { eventBus, Topics } from '../common/EventBus';
import { SimpleDataSource } from '../common/SimpleDataSource';
import {
  AGENT_EVENTS_INTERVAL_MS,
  AGENT_MAX_EVENTS,
  AGENT_MAX_INGEST_BYTES,
  AGENT_POLL_BACKOFF_MS,
  AGENT_TOKEN_REQUIRED_MESSAGE,
  AgentAnnotation,
  AgentCase,
  AgentChatMessage,
  AgentEvent,
  AgentField,
  AgentGuardFinding,
  AgentGuardResult,
  AgentIngestFile,
  AgentMemoryItem,
  AgentMemoryList,
  agentDeriveIngestBaseUrl,
  agentErrorMessage,
  agentEventLabel,
  agentEventSummary,
  agentFormatBytes,
  agentFormatDateTime,
  agentFormatTime,
  agentLinkedModuleLabel,
  agentMemoryKindLabel
} from './AgentTypes';

@Component
export struct AgentPage {
  // 配置
  @State private baseUrl: string = '';
  @State private token: string = '';
  @State private showToken: boolean = false;
  @State private configured: boolean = false;
  @State private tokenSaved: boolean = false;
  @State private authHint: string = '';

  // 连接
  @State private connState: string = '未配置';
  @State private connDetail: string = '';
  @State private pollError: string = '';
  @State private notice: string = '';
  @State private error: string = '';

  // 聊天
  @State private chatInput: string = '';
  @State private messages: AgentChatMessage[] = [];
  @State private sending: boolean = false;

  // 事件流
  @State private events: AgentEvent[] = [];

  // 案件
  @State private cases: AgentCase[] = [];
  @State private casesError: string = '';
  @State private loadingCases: boolean = false;
  @State private selectedCaseId: string = '';
  @State private selectedCaseTitle: string = '';
  @State private overviewFields: AgentField[] = [];
  @State private overviewNote: string = '';
  @State private loadingOverview: boolean = false;
  @State private annotations: AgentAnnotation[] = [];
  @State private annotationsError: string = '';

  // 案件记忆检索（GET /agent/memory）
  @State private memoryQuery: string = '';
  @State private memories: AgentMemoryItem[] = [];
  @State private memoryError: string = '';
  @State private memoryNote: string = '';
  @State private memoryLoading: boolean = false;

  // 眼睛 / 视觉
  @State private visionBusy: boolean = false;
  @State private visionImageUri: string = '';
  @State private visionText: string = '';
  @State private visionError: string = '';

  // 文件入库
  @State private ingestBaseUrl: string = '';
  @State private ingestFiles: AgentIngestFile[] = [];
  @State private ingestListError: string = '';
  @State private loadingIngestList: boolean = false;
  @State private ingestBusy: boolean = false;
  @State private ingestStage: string = '';
  @State private ingestError: string = '';
  @State private ingestNotice: string = '';
  @State private ingestLast: AgentIngestFile | null = null;
  @State private ingestDetail: AgentIngestFile | null = null;
  @State private ingestDetailId: string = '';
  @State private ingestDetailBusy: boolean = false;
  @State private ingestDetailError: string = '';

  private lastSeq: number = 0;
  /** 用户是否手动改过入库地址；未改过则随 Agent host 自动推导 :8767 */
  private ingestCustom: boolean = false;
  private seenSeq: Set<number> = new Set<number>();
  private seenFallback: Set<string> = new Set<string>();
  private generation: number = 0;
  private timer: number = -1;
  private pollInFlight: boolean = false;
  /** 事件轮询连续失败次数（用于指数退避；成功即归零） */
  private pollFailures: number = 0;
  /** 案件列表/入库文件列表单飞标记，避免重复点击并发请求 */
  private casesInFlight: boolean = false;
  private ingestListInFlight: boolean = false;
  /** 本页正在保存配置时忽略自身触发的 config.changed 事件，避免重复刷新 */
  private selfSaving: boolean = false;
  // 设置页保存令牌/地址后（同进程单例配置变更）自动同步本页状态并重启轮询
  private configChangedHandler: (payload: ESObject) => void = (payload: ESObject): void => {
    if (this.selfSaving || this.disposed) {
      return;
    }
    this.reloadFromRepo();
  };
  private inited: boolean = false;
  private disposed: boolean = false;
  private msgSeq: number = 0;
  private chatScroller: Scroller = new Scroller();
  // 聊天消息数据源：与 messages 同步，供 LazyForEach 增量渲染
  private messagesDS: SimpleDataSource<AgentChatMessage> = new SimpleDataSource<AgentChatMessage>();
  /** 对话本地持久化（preferences）：退出/重启后仍可查看历史问答，最多保留 60 条 */
  private chatStore: preferences.Preferences | null = null;
  @State private chatClearConfirm: boolean = false;

  private async loadChatHistory(ctx: common.UIAbilityContext): Promise<void> {
    try {
      this.chatStore = await preferences.getPreferences(ctx, 'xizhao_agent_chat');
      const raw: string = await this.chatStore.get('messages', '[]') as string;
      if (raw.length === 0) {
        return;
      }
      // 对话内容属敏感文本：新格式为 AES-GCM 密文（enc:v1:）；旧明文读取后迁移重写为密文
      let plain: string = raw;
      let legacyPlain: boolean = false;
      if (EncryptUtil.isEncrypted(raw)) {
        try {
          plain = EncryptUtil.decryptSync(raw);
        } catch (de) {
          console.error('[Agent] decrypt chat history failed, keep ciphertext untouched');
          return;
        }
      } else {
        legacyPlain = true;
      }
      const arr: AgentChatMessage[] = JSON.parse(plain) as AgentChatMessage[];
      if (!Array.isArray(arr)) {
        return;
      }
      const valid: AgentChatMessage[] = [];
      let maxId: number = 0;
      for (const m of arr) {
        if (m !== null && m !== undefined && typeof m.text === 'string' &&
          typeof m.role === 'string' && typeof m.id === 'number') {
          valid.push(m);
          if (m.id > maxId) {
            maxId = m.id;
          }
        }
      }
      if (valid.length > 0) {
        this.messages = valid.slice(-60);
        this.messagesDS.setData(this.messages);
        this.msgSeq = maxId;
        if (legacyPlain && EncryptUtil.isReady()) {
          // 旧明文自动加密迁移（失败不影响本次展示）
          void this.saveChatHistory();
        }
        setTimeout((): void => { this.scrollChat(); }, 120);
      }
    } catch (e) {
      console.error(`[Agent] load chat history failed: ${JSON.stringify(e)}`);
    }
  }

  private async saveChatHistory(): Promise<void> {
    try {
      if (this.chatStore === null) {
        return;
      }
      if (!EncryptUtil.isReady()) {
        // 加密不可用时不写明文，避免对话内容明文落盘
        console.error('[Agent] crypto not ready, skip chat history persist');
        return;
      }
      const list: AgentChatMessage[] = this.messages.length > 60
        ? this.messages.slice(this.messages.length - 60) : this.messages;
      let payload: string = '';
      try {
        payload = EncryptUtil.encryptSync(JSON.stringify(list));
      } catch (ee) {
        console.error('[Agent] encrypt chat history failed, skip persist');
        return;
      }
      await this.chatStore.put('messages', payload);
      await this.chatStore.flush();
    } catch (e) {
      console.error(`[Agent] save chat history failed: ${JSON.stringify(e)}`);
    }
  }

  private async clearStoredChatHistory(): Promise<void> {
    try {
      if (this.chatStore !== null) {
        await this.chatStore.delete('messages');
        await this.chatStore.flush();
      }
    } catch (e) {
      console.error(`[Agent] clear chat history failed: ${JSON.stringify(e)}`);
    }
  }

  private clearChatHistory(): void {
    this.messages = [];
    this.messagesDS.setData([]);
    this.chatClearConfirm = false;
    void this.clearStoredChatHistory();
    promptAction.showToast({ message: '对话记录已清空' });
    const d: Record<string, Object> = {};
    d['removed'] = true;
    stepReporter.step('agent', 'chat_cleared', this.selectedCaseId, this.selectedCaseTitle, 'ok', d);
  }

  aboutToAppear(): void {
    eventBus.on('agent.config.changed', this.configChangedHandler);
    this.init();
  }

  aboutToDisappear(): void {
    eventBus.off('agent.config.changed', this.configChangedHandler);
    this.disposed = true;
    this.stopPolling();
  }

  /** 配置变化后从仓库重新读取地址/令牌/入库地址并重启轮询与案件加载 */
  private async reloadFromRepo(): Promise<void> {
    try {
      const cfg = agentRepo.getConfig();
      const savedIngest: string = uploadService.getIngestBaseUrl();
      const derivedIngest: string = agentDeriveIngestBaseUrl(cfg.baseUrl);
      this.baseUrl = cfg.baseUrl;
      this.token = cfg.token;
      this.tokenSaved = cfg.token.trim().length > 0;
      this.ingestCustom = savedIngest.length > 0 && savedIngest !== derivedIngest;
      this.ingestBaseUrl = savedIngest.length > 0 ? savedIngest : derivedIngest;
      this.configured = cfg.baseUrl.trim().length > 0;
      this.generation++;
      this.stopPolling();
      this.pollFailures = 0;
      this.pollError = '';
      this.casesError = '';
      this.authHint = '';
      this.casesInFlight = false;
      this.ingestListInFlight = false;
      if (this.configured) {
        this.startPolling();
        await this.loadCases();
        await this.checkConnection();
        if (this.selectedCaseId.length > 0) {
          this.loadCaseDetail(this.selectedCaseId);
          this.loadIngestFiles();
          void this.loadMemories();
        }
      } else {
        this.connState = '未配置';
        this.connDetail = '直连已停用，不会发送任何请求';
      }
    } catch (e) {
      this.error = `刷新直连配置失败：${agentErrorMessage(e)}`;
    }
  }

  private async init(): Promise<void> {
    if (this.inited) {
      return;
    }
    try {
      const ctx: common.UIAbilityContext = getContext(this) as common.UIAbilityContext;
      await agentRepo.ensureInit(ctx);
      await uploadService.ensureInit(ctx);
      await this.loadChatHistory(ctx);
      const cfg = agentRepo.getConfig();
      this.baseUrl = cfg.baseUrl;
      this.token = cfg.token;
      this.tokenSaved = cfg.token.trim().length > 0;
      this.ingestCustom = false;
      this.ingestBaseUrl = agentDeriveIngestBaseUrl(cfg.baseUrl);
      this.configured = cfg.baseUrl.trim().length > 0;
      this.inited = true;
      if (this.configured) {
        this.startPolling();
        this.loadCases();
        this.checkConnection();
      } else {
        this.connState = '未配置';
        this.connDetail = '请在「设置→同步与令牌（犀照）」配置桌面地址与令牌';
      }
    } catch (e) {
      this.error = `初始化直连配置失败：${agentErrorMessage(e)}`;
      this.connState = '初始化失败';
    }
  }

  // ---------------- 连接与轮询 ----------------

  private connColor(): string {
    if (!this.configured) {
      return Theme.TEXT_TERTIARY;
    }
    if (this.connState === '已连接') {
      return Theme.SUCCESS;
    }
    if (this.connState === '连接中…') {
      return Theme.WARNING;
    }
    return Theme.ERROR;
  }

  /** 当前配置是否已填写同步令牌（除 /ping 外的接口都要求令牌） */
  private hasToken(): boolean {
    return agentRepo.getConfig().token.trim().length > 0;
  }

  private async checkConnection(): Promise<void> {
    if (!this.configured) {
      this.connState = '未配置';
      this.connDetail = '填写基础地址并保存后启用';
      return;
    }
    if (this.disposed) {
      return;
    }
    const gen: number = this.generation;
    this.connState = '连接中…';
    this.connDetail = '正在探测 /ping';
    try {
      const ping = await agentClient.ping(agentRepo.getConfig());
      if (this.disposed || gen !== this.generation) {
        return;
      }
      if (!this.hasToken()) {
        // 网络可达但未配置令牌：明确提示配置，不误报“已连接”
        this.connState = '未配置令牌';
        this.connDetail = '网络可达，但未配置同步令牌';
        this.authHint = AGENT_TOKEN_REQUIRED_MESSAGE;
        return;
      }
      this.connState = ping.ok ? '已连接' : '连接失败';
      this.connDetail = ping.detail;
      this.authHint = '';
    } catch (e) {
      if (this.disposed || gen !== this.generation) {
        return;
      }
      this.connState = '连接失败';
      this.connDetail = agentErrorMessage(e);
      this.noteAuthError(this.connDetail);
    }
  }

  private noteAuthError(msg: string): void {
    if (msg.indexOf('401') >= 0 || msg.indexOf('鉴权') >= 0 || msg.indexOf('令牌') >= 0 ||
      msg.indexOf('429') >= 0 || msg.indexOf('限流') >= 0) {
      this.authHint = '请在 设置→同步与令牌 填写与桌面犀照「设置」一致的桌面同步令牌（X-Sync-Token）';
    }
  }

  private startPolling(): void {
    if (this.timer >= 0 || !this.configured) {
      return;
    }
    if (!this.hasToken()) {
      // 未配置令牌：不启动轮询、不发任何非 /ping 请求，避免触发服务端失败限流
      this.connState = '未配置令牌';
      this.connDetail = '请在 设置→同步与令牌 填写桌面同步令牌';
      this.authHint = AGENT_TOKEN_REQUIRED_MESSAGE;
      return;
    }
    this.pollFailures = 0;
    this.schedulePoll(0);
  }

  /** 单次 setTimeout 链式调度：支持退避，替代固定 1s interval */
  private schedulePoll(delayMs: number): void {
    if (this.disposed || !this.configured) {
      return;
    }
    if (this.timer >= 0) {
      clearTimeout(this.timer);
      this.timer = -1;
    }
    this.timer = setTimeout((): void => {
      this.timer = -1;
      this.pollOnce();
    }, delayMs);
  }

  private stopPolling(): void {
    if (this.timer >= 0) {
      clearTimeout(this.timer);
      this.timer = -1;
    }
  }

  private async pollOnce(): Promise<void> {
    if (!this.configured || this.disposed) {
      return;
    }
    if (!this.hasToken()) {
      this.connState = '未配置令牌';
      this.connDetail = '请在 设置→同步与令牌 填写桌面同步令牌';
      this.authHint = AGENT_TOKEN_REQUIRED_MESSAGE;
      return;
    }
    if (this.pollInFlight) {
      this.schedulePoll(AGENT_EVENTS_INTERVAL_MS);
      return;
    }
    this.pollInFlight = true;
    const gen: number = this.generation;
    let nextDelay: number = AGENT_EVENTS_INTERVAL_MS;
    try {
      const list: AgentEvent[] = await agentClient.fetchEvents(agentRepo.getConfig(), this.lastSeq);
      if (this.disposed || gen !== this.generation) {
        return;
      }
      this.pollFailures = 0;
      if (this.connState !== '已连接') {
        this.connState = '已连接';
        this.connDetail = '事件轮询正常';
      }
      if (this.pollError.length > 0) {
        this.pollError = '';
      }
      this.authHint = '';
      this.applyEvents(list);
    } catch (e) {
      if (this.disposed || gen !== this.generation) {
        return;
      }
      // 连续失败（401/429/网络等）指数退避：1.5s→3s→6s→12s→15s 上限
      this.pollFailures = Math.min(this.pollFailures + 1, AGENT_POLL_BACKOFF_MS.length);
      const idx: number = Math.min(this.pollFailures - 1, AGENT_POLL_BACKOFF_MS.length - 1);
      nextDelay = AGENT_POLL_BACKOFF_MS[idx];
      this.connState = '连接异常';
      this.pollError = agentErrorMessage(e);
      if (this.pollError.indexOf('HTTP 401') >= 0 || this.pollError.indexOf('HTTP 429') >= 0) {
        // 令牌错误/服务限流：至少 60 秒后再试，避免 60 秒窗口内累计 5 次失败再次触发服务端限流
        nextDelay = Math.max(nextDelay, 60000);
      }
      this.noteAuthError(this.pollError);
    } finally {
      this.pollInFlight = false;
      if (!this.disposed && gen === this.generation && this.configured && this.hasToken()) {
        this.schedulePoll(nextDelay);
      }
    }
  }

  private applyEvents(list: AgentEvent[]): void {
    let maxSeq: number = this.lastSeq;
    const fresh: AgentEvent[] = [];
    for (const ev of list) {
      if (ev.seq > maxSeq) {
        maxSeq = ev.seq;
      }
      if (ev.seq > 0) {
        if (this.seenSeq.has(ev.seq)) {
          continue;
        }
        this.seenSeq.add(ev.seq);
      } else {
        // 后端未提供 seq 时按内容兜底去重，避免每秒重复追加同一事件
        const fallbackKey: string = `${ev.type}|${ev.createdAt}|${agentEventSummary(ev)}`;
        if (this.seenFallback.has(fallbackKey)) {
          continue;
        }
        this.seenFallback.add(fallbackKey);
      }
      fresh.push(ev);
    }
    this.lastSeq = maxSeq;
    if (this.seenSeq.size > 20000) {
      this.seenSeq.clear();
    }
    if (this.seenFallback.size > 2000) {
      this.seenFallback.clear();
    }
    if (fresh.length === 0) {
      return;
    }
    let ingested: boolean = false;
    for (const ev of fresh) {
      if (ev.type.toLowerCase().indexOf('file.ingested') >= 0) {
        ingested = true;
        break;
      }
    }
    if (ingested) {
      this.ingestNotice = '收到 file.ingested 事件：正在刷新入库文件列表';
      this.loadIngestFiles();
      promptAction.showToast({ message: '犀照已入库新文件' });
    }
    const desc: AgentEvent[] = [];
    for (let i: number = fresh.length - 1; i >= 0; i--) {
      desc.push(fresh[i]);
    }
    this.events = desc.concat(this.events).slice(0, AGENT_MAX_EVENTS);
  }

  // ---------------- 配置 ----------------

  private openUnifiedSettings(): void {
    eventBus.emit(Topics.NAV_TAB, { tab: NAV_TAB_SETTINGS });
    eventBus.emit(Topics.SETTINGS_FOCUS, { group: 'sync' });
  }

  private async saveConfig(): Promise<void> {
    this.error = '';
    this.notice = '';
    const url: string = this.baseUrl.trim();
    const lower: string = url.toLowerCase();
    if (url.length > 0 && !lower.startsWith('http://') && !lower.startsWith('https://')) {
      this.error = '基础地址必须以 http:// 或 https:// 开头';
      return;
    }
    let ingest: string = this.ingestBaseUrl.trim();
    if (!this.ingestCustom || ingest.length === 0) {
      ingest = agentDeriveIngestBaseUrl(url);
    }
    const ingestLower: string = ingest.toLowerCase();
    if (ingest.length > 0 && !ingestLower.startsWith('http://') && !ingestLower.startsWith('https://')) {
      this.error = '入库地址必须以 http:// 或 https:// 开头';
      return;
    }
    this.selfSaving = true;
    try {
      await agentRepo.saveConfig(url, this.token);
      await uploadService.saveIngestBaseUrl(ingest);
    } finally {
      this.selfSaving = false;
    }
    apiConfigSync.invalidate();
    this.generation++;
    this.baseUrl = url;
    this.token = this.token.trim();
    this.tokenSaved = this.token.length > 0;
    this.authHint = '';
    this.ingestBaseUrl = ingest;
    this.configured = url.length > 0;
    // 保存令牌/地址后立即触发一次队列冲刷（包含等待鉴权的任务）
    await syncQueue.refreshAfterConfigChange();

    this.stopPolling();
    this.pollFailures = 0;
    this.lastSeq = 0;
    this.seenSeq.clear();
    this.seenFallback.clear();
    this.events = [];
    this.pollError = '';
    this.cases = [];
    this.casesError = '';
    this.loadingCases = false;
    this.casesInFlight = false;
    this.ingestListInFlight = false;
    this.selectedCaseId = '';
    this.selectedCaseTitle = '';
    this.overviewFields = [];
    this.overviewNote = '';
    this.loadingOverview = false;
    this.annotations = [];
    this.annotationsError = '';
    this.ingestFiles = [];
    this.ingestListError = '';
    this.loadingIngestList = false;
    this.ingestLast = null;
    this.ingestDetail = null;
    this.ingestDetailId = '';
    this.ingestError = '';
    this.ingestNotice = '';
    this.ingestBusy = false;
    this.ingestStage = '';

    if (this.configured) {
      this.notice = '配置已保存到本机';
      this.startPolling();
      this.loadCases();
      this.checkConnection();
    } else {
      this.connState = '未配置';
      this.connDetail = '直连已停用，不会发送任何请求';
      this.notice = '已清除基础地址，直连停用';
    }
    promptAction.showToast({ message: this.notice });
  }

  // ---------------- 聊天 ----------------

  private pushMessage(role: string, text: string): void {
    this.msgSeq++;
    const m: AgentChatMessage = {
      id: this.msgSeq,
      role: role,
      text: text,
      ts: Date.now()
    };
    this.messages = [...this.messages, m];
    this.messagesDS.setData(this.messages);
    this.scrollChat();
    void this.saveChatHistory();
  }

  private scrollChat(): void {
    setTimeout((): void => {
      try {
        this.chatScroller.scrollEdge(Edge.Bottom);
      } catch (e) {
        // 聊天区域尚未布局时忽略
      }
    }, 60);
  }

  /** 把护栏 findings 拼成可读文本（不编造，只展示后端返回的规则与说明） */
  private guardFindingsText(findings: AgentGuardFinding[]): string {
    const parts: string[] = [];
    for (const f of findings) {
      const rule: string = f.rule.length > 0 ? `[${f.rule}]` : '';
      const sev: string = f.severity.length > 0 ? `(${f.severity})` : '';
      const msg: string = f.message.length > 0 ? ` ${f.message}` : '';
      const line: string = `${rule}${sev}${msg}`.trim();
      if (line.length > 0) {
        parts.push(line);
      }
    }
    return parts.join('；');
  }

  private async sendChat(): Promise<void> {
    const text: string = this.chatInput.trim();
    if (text.length === 0 || this.sending) {
      return;
    }
    if (!this.configured) {
      this.pushMessage('error', '未配置桌面犀照 Agent：请先填写基础地址并保存');
      return;
    }
    this.sending = true;
    const dq: Record<string, Object> = {};
    dq['length'] = text.length;
    const rq: Record<string, string> = {};
    if (this.selectedCaseId.length > 0) {
      rq['caseId'] = this.selectedCaseId;
    }
    // 发送前安全护栏检查（POST /agent/guard/check）：失败/未部署不阻断原聊天流程
    try {
      const guard: AgentGuardResult = await agentClient.checkGuard(agentRepo.getConfig(), text, 'input');
      const dg: Record<string, Object> = {};
      dg['action'] = guard.action;
      dg['findings'] = guard.findings.length;
      stepReporter.step('agent', 'guard_checked', this.selectedCaseId, this.selectedCaseTitle, 'ok', dg, rq);
      if (guard.action === 'block') {
        const detail: string = this.guardFindingsText(guard.findings);
        this.pushMessage('error',
          `输入安全检查已阻止发送${detail.length > 0 ? `：${detail}` : '（命中安全规则）'}。请修改内容后重试。`);
        stepReporter.step('agent', 'question_blocked', this.selectedCaseId, this.selectedCaseTitle,
          'blocked', dg, rq);
        this.sending = false;
        return;
      }
      if (guard.action === 'flag') {
        const detail: string = this.guardFindingsText(guard.findings);
        this.pushMessage('system', `安全检查提示（已允许发送）：${detail.length > 0 ? detail : '命中护栏标记'}`);
      }
    } catch (e) {
      // 护栏接口不可用或未部署：记录失败但不阻断
      stepReporter.step('agent', 'guard_checked', this.selectedCaseId, this.selectedCaseTitle,
        'failed', undefined, rq);
    }
    this.pushMessage('user', text);
    this.chatInput = '';
    stepReporter.step('agent', 'question_sent', this.selectedCaseId, this.selectedCaseTitle, 'started', dq, rq);
    try {
      const reply: string = await agentClient.chat(agentRepo.getConfig(), text, this.selectedCaseId);
      this.pushMessage('agent', reply);
      const dr: Record<string, Object> = {};
      dr['replyLength'] = reply.length;
      stepReporter.step('agent', 'question_answered', this.selectedCaseId, this.selectedCaseTitle, 'ok', dr, rq);
    } catch (e) {
      this.pushMessage('error', agentErrorMessage(e));
      stepReporter.step('agent', 'question_answered', this.selectedCaseId, this.selectedCaseTitle, 'failed', undefined, rq);
    } finally {
      this.sending = false;
    }
  }

  // ---------------- 案件记忆 ----------------

  /** 按当前案件 + 关键词检索记忆（GET /agent/memory?case_id=&q=&limit=10） */
  private async loadMemories(): Promise<void> {
    const caseId: string = this.selectedCaseId;
    const keyword: string = this.memoryQuery.trim();
    const rm: Record<string, string> = refs1('caseId', caseId);
    if (!this.configured) {
      this.memoryError = '未配置服务，无法检索案件记忆';
      this.memories = [];
      return;
    }
    if (caseId.length === 0) {
      this.memoryError = '请先在上方选择一个案件';
      this.memories = [];
      return;
    }
    this.memoryLoading = true;
    this.memoryError = '';
    this.memoryNote = '';
    const dm: Record<string, Object> = {};
    dm['hasQuery'] = keyword.length > 0;
    stepReporter.step('agent', 'memory_searched', caseId, this.selectedCaseTitle, 'started', dm, rm);
    try {
      const res: AgentMemoryList =
        await agentClient.fetchMemory(agentRepo.getConfig(), caseId, keyword, 10);
      if (this.disposed || this.selectedCaseId !== caseId) {
        return;
      }
      this.memories = res.items;
      if (res.total > res.items.length) {
        this.memoryNote = `共 ${res.total} 条，展示前 ${res.items.length} 条`;
      }
      const dd: Record<string, Object> = {};
      dd['count'] = res.items.length;
      dd['total'] = res.total;
      stepReporter.step('agent', 'memory_searched', caseId, this.selectedCaseTitle, 'ok', dd, rm);
    } catch (e) {
      if (this.disposed || this.selectedCaseId !== caseId) {
        return;
      }
      this.memories = [];
      this.memoryError = `记忆检索失败：${agentErrorMessage(e)}`;
      stepReporter.step('agent', 'memory_searched', caseId, this.selectedCaseTitle, 'failed', undefined, rm);
    } finally {
      if (!this.disposed && this.selectedCaseId === caseId) {
        this.memoryLoading = false;
      }
    }
  }

  /** 点击记忆条目：把内容填入提问输入框（不自动发送） */
  private pickMemory(m: AgentMemoryItem): void {
    const text: string = m.content.trim().length > 0 ? m.content.trim() : m.title.trim();
    if (text.length === 0) {
      return;
    }
    this.chatInput = text;
    promptAction.showToast({ message: '已填入提问框，可编辑后发送' });
    const dp: Record<string, Object> = {};
    dp['memoryId'] = m.id;
    stepReporter.step('agent', 'memory_picked', this.selectedCaseId, this.selectedCaseTitle, 'ok', dp);
  }

  // ---------------- 案件 ----------------

  private async loadCases(): Promise<void> {
    if (!this.configured) {
      this.cases = [];
      return;
    }
    if (!this.hasToken()) {
      // 令牌为空快速失败：不发网络请求，给出明确配置提示而非 401/429
      this.casesError = AGENT_TOKEN_REQUIRED_MESSAGE;
      this.authHint = AGENT_TOKEN_REQUIRED_MESSAGE;
      this.loadingCases = false;
      return;
    }
    if (this.casesInFlight) {
      return;
    }
    this.casesInFlight = true;
    this.loadingCases = true;
    this.casesError = '';
    const gen: number = this.generation;
    try {
      const list: AgentCase[] = await agentClient.fetchCases(agentRepo.getConfig());
      if (this.disposed || gen !== this.generation) {
        return;
      }
      this.cases = list;
    } catch (e) {
      if (this.disposed || gen !== this.generation) {
        return;
      }
      this.casesError = agentErrorMessage(e);
      this.noteAuthError(this.casesError);
    } finally {
      this.casesInFlight = false;
      if (gen === this.generation) {
        this.loadingCases = false;
      }
    }
  }

  private selectCase(c: AgentCase): void {
    this.selectedCaseId = c.id;
    const no: string = c.caseNo;
    const title: string = c.title;
    if (no.length > 0 && title.length > 0) {
      this.selectedCaseTitle = `${no} · ${title}`;
    } else if (no.length > 0) {
      this.selectedCaseTitle = no;
    } else if (title.length > 0) {
      this.selectedCaseTitle = title;
    } else {
      this.selectedCaseTitle = c.id;
    }
    const rc: Record<string, string> = {};
    rc['caseId'] = c.id;
    stepReporter.step('agent', 'case_selected', c.id, this.selectedCaseTitle, 'ok', undefined, rc);
    this.overviewFields = [];
    this.overviewNote = '正在加载案件概要…';
    this.annotations = [];
    this.annotationsError = '';
    this.ingestFiles = [];
    this.ingestListError = '';
    this.ingestDetail = null;
    this.ingestDetailId = '';
    this.ingestLast = null;
    this.memories = [];
    this.memoryError = '';
    this.memoryNote = '';
    this.memoryLoading = false;
    this.loadCaseDetail(c.id);
    this.loadIngestFiles();
    void this.loadMemories();
  }

  private async loadCaseDetail(caseId: string): Promise<void> {
    if (!this.configured) {
      this.overviewNote = '未配置服务，无法加载案件概要';
      return;
    }
    const cfg = agentRepo.getConfig();
    this.loadingOverview = true;
    try {
      const ov = await agentClient.fetchOverview(cfg, caseId);
      if (this.selectedCaseId === caseId && !this.disposed) {
        this.overviewFields = ov.fields;
        this.overviewNote = ov.fields.length === 0 ? '后端未返回可展示的案件概要字段' : '';
      }
    } catch (e) {
      if (this.selectedCaseId === caseId && !this.disposed) {
        this.overviewNote = `案件概要加载失败：${agentErrorMessage(e)}`;
      }
    } finally {
      if (this.selectedCaseId === caseId) {
        this.loadingOverview = false;
      }
    }
    if (this.selectedCaseId !== caseId || this.disposed) {
      return;
    }
    try {
      const ann: AgentAnnotation[] = await agentClient.fetchAnnotations(cfg, caseId);
      if (this.selectedCaseId === caseId && !this.disposed) {
        this.annotations = ann;
      }
    } catch (e) {
      if (this.selectedCaseId === caseId && !this.disposed) {
        this.annotationsError = `场景标注加载失败：${agentErrorMessage(e)}`;
      }
    }
  }

  // ---------------- 眼睛 / 相机 ----------------

  private async captureAndAnalyze(): Promise<void> {
    this.visionError = '';
    this.notice = '';
    if (!this.configured) {
      this.visionError = '未配置桌面犀照 Agent：请先填写基础地址并保存，再使用相机分析';
      return;
    }
    if (this.visionBusy) {
      return;
    }
    let uri: string = '';
    try {
      const ctx: common.UIAbilityContext = getContext(this) as common.UIAbilityContext;
      const profile: cameraPicker.PickerProfile = {
        cameraPosition: camera.CameraPosition.CAMERA_POSITION_BACK
      };
      const result: cameraPicker.PickerResult = await cameraPicker.pick(
        ctx, [cameraPicker.PickerMediaType.PHOTO], profile);
      if (result.resultCode !== 0 || result.resultUri.length === 0) {
        this.notice = '未拍摄照片';
        return;
      }
      uri = result.resultUri;
    } catch (e) {
      this.visionError = `调用系统相机失败：${agentErrorMessage(e)}`;
      return;
    }
    this.visionImageUri = uri;
    this.visionText = '';
    this.visionBusy = true;
    stepReporter.step('agent', 'vision_started', this.selectedCaseId, this.selectedCaseTitle, 'started');
    try {
      const text: string = await agentClient.analyzeImage(agentRepo.getConfig(), uri, this.selectedCaseId);
      this.visionText = text;
      const dv: Record<string, Object> = {};
      dv['length'] = text.length;
      stepReporter.step('agent', 'vision_finished', this.selectedCaseId, this.selectedCaseTitle, 'ok', dv);
    } catch (e) {
      this.visionError = agentErrorMessage(e);
      stepReporter.step('agent', 'vision_finished', this.selectedCaseId, this.selectedCaseTitle, 'failed');
    } finally {
      this.visionBusy = false;
    }
  }

  // ---------------- 文件入库 ----------------

  /** 上传前置检查：已配置、已选案件、入库地址合法；失败写入 ingestError */
  private guardIngest(action: string): boolean {
    if (!this.configured) {
      this.ingestError = `未配置桌面犀照 Agent：无法${action}`;
      return false;
    }
    if (!this.hasToken()) {
      this.ingestError = AGENT_TOKEN_REQUIRED_MESSAGE;
      return false;
    }
    if (this.selectedCaseId.length === 0) {
      this.ingestError = `请先在上方“案件”中选择一个案件，再${action}`;
      return false;
    }
    const base: string = this.ingestBaseUrl.trim();
    if (base.length === 0) {
      this.ingestError = '未配置文件入库服务地址（请在直连配置中填写，默认 Agent host:8767）';
      return false;
    }
    const lower: string = base.toLowerCase();
    if (!lower.startsWith('http://') && !lower.startsWith('https://')) {
      this.ingestError = '入库地址必须以 http:// 或 https:// 开头';
      return false;
    }
    return true;
  }

  private async loadIngestFiles(): Promise<void> {
    if (this.disposed || !this.configured || this.selectedCaseId.length === 0) {
      return;
    }
    if (!this.hasToken()) {
      this.ingestListError = AGENT_TOKEN_REQUIRED_MESSAGE;
      this.loadingIngestList = false;
      return;
    }
    if (this.ingestListInFlight) {
      return;
    }
    const base: string = this.ingestBaseUrl.trim();
    if (base.length === 0) {
      this.ingestListError = '未配置文件入库服务地址';
      return;
    }
    this.ingestListInFlight = true;
    const gen: number = this.generation;
    const caseId: string = this.selectedCaseId;
    this.loadingIngestList = true;
    try {
      const list: AgentIngestFile[] = await agentClient.fetchIngestList(
        agentRepo.getConfig(), base, caseId);
      if (this.disposed || gen !== this.generation || this.selectedCaseId !== caseId) {
        return;
      }
      this.ingestFiles = list;
      this.ingestListError = '';
    } catch (e) {
      if (this.disposed || gen !== this.generation || this.selectedCaseId !== caseId) {
        return;
      }
      this.ingestListError = `文件列表加载失败：${agentErrorMessage(e)}`;
    } finally {
      this.ingestListInFlight = false;
      if (gen === this.generation) {
        this.loadingIngestList = false;
      }
    }
  }

  private async pickDocumentAndIngest(): Promise<void> {
    if (this.ingestBusy || !this.guardIngest('选择文件入库')) {
      return;
    }
    this.ingestError = '';
    this.ingestNotice = '';
    let uri: string = '';
    try {
      const ctx: common.UIAbilityContext = getContext(this) as common.UIAbilityContext;
      uri = await uploadService.pickDocument(ctx);
    } catch (e) {
      this.ingestError = `打开文件选择器失败：${agentErrorMessage(e)}`;
      return;
    }
    if (uri.length === 0) {
      this.ingestNotice = '未选择文件';
      return;
    }
    await this.ingestFromUri(uri, `upload_${Date.now()}.bin`);
  }

  private async captureAndIngest(): Promise<void> {
    if (this.ingestBusy || !this.guardIngest('拍照入库')) {
      return;
    }
    this.ingestError = '';
    this.ingestNotice = '';
    let uri: string = '';
    try {
      const ctx: common.UIAbilityContext = getContext(this) as common.UIAbilityContext;
      uri = await uploadService.capturePhoto(ctx);
    } catch (e) {
      this.ingestError = `调用系统相机失败：${agentErrorMessage(e)}`;
      return;
    }
    if (uri.length === 0) {
      this.ingestNotice = '未拍摄照片';
      return;
    }
    await this.ingestFromUri(uri, `camera_${Date.now()}.jpg`);
  }

  private async pickPhotoAndIngest(): Promise<void> {
    if (this.ingestBusy || !this.guardIngest('相册照片入库')) {
      return;
    }
    this.ingestError = '';
    this.ingestNotice = '';
    let uri: string = '';
    try {
      const ctx: common.UIAbilityContext = getContext(this) as common.UIAbilityContext;
      uri = await uploadService.pickPhoto(ctx);
    } catch (e) {
      const msg: string = agentErrorMessage(e);
      const hint: string = msg.toLowerCase().indexOf('permission') >= 0 || msg.indexOf('201') >= 0
        ? '（请在系统设置中允许本应用访问照片）'
        : '';
      this.ingestError = `打开相册失败：${msg}${hint}`;
      return;
    }
    if (uri.length === 0) {
      this.ingestNotice = '未选择照片';
      return;
    }
    await this.ingestFromUri(uri, `photo_${Date.now()}.jpg`);
  }

  /** 读取真实字节 -> POST /ingest/file -> 展示后端真实分类 */
  private async ingestFromUri(uri: string, fallbackName: string): Promise<void> {
    if (this.ingestBusy) {
      return;
    }
    const gen: number = this.generation;
    const caseId: string = this.selectedCaseId;
    const base: string = this.ingestBaseUrl.trim();
    this.ingestBusy = true;
    this.ingestError = '';
    this.ingestNotice = '';
    this.ingestLast = null;
    this.ingestStage = '读取文件…';
    stepReporter.step('agent', 'ingest_started', caseId, this.selectedCaseTitle, 'started',
      undefined, fallbackName.length > 0 ? refs1('evidenceRef', fallbackName) : undefined);
    try {
      let picked: AgentPickedUpload | null = null;
      try {
        picked = uploadService.readUpload(uri, fallbackName);
      } catch (e) {
        this.ingestError = agentErrorMessage(e);
        return;
      }
      if (picked === null || this.disposed || gen !== this.generation) {
        return;
      }
      const name: string = picked.name;
      const size: number = picked.size;
      this.ingestStage = `上传中 · ${name}（${agentFormatBytes(size)}）`;
      const file: AgentIngestFile = await agentClient.ingestUpload(
        agentRepo.getConfig(), base, caseId, name, picked.data);
      if (this.disposed || gen !== this.generation) {
        return;
      }
      this.ingestLast = file;
      if (file.error.length > 0) {
        this.ingestError = `入库失败：${file.error}`;
        stepReporter.step('agent', 'ingest_finished', caseId, this.selectedCaseTitle, 'failed',
          undefined, refs1('evidenceRef', name));
      } else {
        this.ingestNotice = `入库完成：${file.title.length > 0 ? file.title : name} · 关联${
          agentLinkedModuleLabel(file.linkedModule)}`;
        promptAction.showToast({ message: '文件已入库' });
        const di: Record<string, Object> = {};
        di['linkedModule'] = agentLinkedModuleLabel(file.linkedModule);
        stepReporter.step('agent', 'ingest_finished', caseId, this.selectedCaseTitle, 'ok', di,
          refs1('evidenceRef', name));
      }
      this.loadIngestFiles();
    } catch (e) {
      if (!this.disposed && gen === this.generation) {
        this.ingestError = agentErrorMessage(e);
        stepReporter.step('agent', 'ingest_finished', caseId, this.selectedCaseTitle, 'failed');
      }
    } finally {
      if (gen === this.generation) {
        this.ingestBusy = false;
        this.ingestStage = '';
      }
    }
  }

  private async openIngestDetail(item: AgentIngestFile): Promise<void> {
    if (!this.configured || this.ingestBaseUrl.trim().length === 0) {
      return;
    }
    const gen: number = this.generation;
    const id: string = item.id;
    if (id.length === 0) {
      this.ingestDetail = item;
      this.ingestDetailId = '';
      this.ingestDetailError = '';
      return;
    }
    this.ingestDetailId = id;
    this.ingestDetail = item;
    this.ingestDetailError = '';
    this.ingestDetailBusy = true;
    try {
      const file: AgentIngestFile = await agentClient.fetchIngestFile(
        agentRepo.getConfig(), this.ingestBaseUrl.trim(), id);
      if (this.disposed || gen !== this.generation || this.ingestDetailId !== id) {
        return;
      }
      this.ingestDetail = file;
    } catch (e) {
      if (this.disposed || gen !== this.generation || this.ingestDetailId !== id) {
        return;
      }
      this.ingestDetailError = `文件详情加载失败：${agentErrorMessage(e)}`;
    } finally {
      if (gen === this.generation) {
        this.ingestDetailBusy = false;
      }
    }
  }

  private ingestLinkedText(f: AgentIngestFile): string {
    const label: string = agentLinkedModuleLabel(f.linkedModule);
    if (f.linkedId.length > 0) {
      return `${label} · ${f.linkedId}`;
    }
    return label;
  }

  private ingestResultMeta(f: AgentIngestFile): string {
    let text: string = `关联模块：${this.ingestLinkedText(f)}`;
    if (f.sizeBytes > 0) {
      text = `${text} · ${agentFormatBytes(f.sizeBytes)}`;
    }
    return text;
  }

  private clock(ts: number): string {
    const d: Date = new Date(ts);
    const pad = (n: number): string => n < 10 ? `0${n}` : `${n}`;
    return `${pad(d.getHours())}:${pad(d.getMinutes())}`;
  }

  private caseLabel(): string {
    if (this.selectedCaseId.length === 0) {
      return '未选择案件';
    }
    return this.selectedCaseTitle.length > 0 ? this.selectedCaseTitle : this.selectedCaseId;
  }

  // ---------------- UI ----------------

  build() {
    Scroll() {
      Column({ space: 12 }) {
        // 标题
        Row() {
          Column() {
            PageHeader({ title: '闻简 · 犀照直连', subtitle: '手持相机之眼 × 桌面 Agent 实时联动' })
          }
          .alignItems(HorizontalAlign.Start)
          .layoutWeight(1)
          Text(this.connState)
            .fontSize(10)
            .fontWeight(FontWeight.Medium)
            .fontColor(this.connColor())
            .padding({ left: 10, right: 10, top: 6, bottom: 6 })
            .backgroundColor(this.connState === '已连接' ? 'rgba(16,185,129,0.12)' : 'rgba(15,23,42,0.06)')
            .borderRadius(12)
        }
        .width('100%')
        .margin({ top: 4 })

        if (!this.configured) {
          Row({ space: 8 }) {
            Text('!')
              .fontSize(13)
              .fontWeight(FontWeight.Bold)
              .fontColor(Theme.WARNING)
              .textAlign(TextAlign.Center)
              .width(22)
              .height(22)
              .backgroundColor('rgba(245,158,11,0.16)')
              .borderRadius(11)
            Text(this.connDetail.length > 0 ? this.connDetail
              : '未配置桌面 Agent：聊天、事件、案件与视觉分析均停用，不会发送任何请求')
              .fontSize(11)
              .fontColor(Theme.TEXT_SECONDARY)
              .layoutWeight(1)
              .lineHeight(16)
          }
          .padding(12)
          .width('100%')
          .backgroundColor(Theme.GLASS_CARD)
          .borderRadius(14)
          .border({ width: 1, color: 'rgba(245,158,11,0.35)' })
        }

        if (this.error.length > 0) {
          Text(this.error)
            .fontSize(11)
            .fontColor(Theme.ERROR)
            .width('100%')
            .padding(10)
            .backgroundColor('rgba(239,68,68,0.08)')
            .borderRadius(10)
        }
        if (this.notice.length > 0) {
          Text(this.notice)
            .fontSize(11)
            .fontColor(Theme.SUCCESS)
            .width('100%')
            .padding(10)
            .backgroundColor('rgba(16,185,129,0.08)')
            .borderRadius(10)
        }
        if (this.authHint.length > 0) {
          Text(this.authHint)
            .fontSize(11)
            .fontColor(Theme.WARNING)
            .width('100%')
            .padding(10)
            .backgroundColor('rgba(245,158,11,0.12)')
            .borderRadius(10)
            .lineHeight(16)
        }

        // 连接配置
        Column({ space: 9 }) {
          Row() {
            Text('直连配置')
              .fontSize(14)
              .fontWeight(FontWeight.Medium)
              .fontColor(Theme.TEXT_PRIMARY)
            Blank()
            Row({ space: 5 }) {
              Column()
                .width(8)
                .height(8)
                .borderRadius(4)
                .backgroundColor(this.connColor())
              Text(this.connDetail.length > 0 ? this.connDetail : '未探测')
                .fontSize(9)
                .fontColor(Theme.TEXT_TERTIARY)
                .maxLines(1)
                .textOverflow({ overflow: TextOverflow.Ellipsis })
                .constraintSize({ maxWidth: 160 })
            }
          }
          .width('100%')

          Text(`犀照地址：${this.baseUrl.trim().length > 0 ? this.baseUrl : '未配置'}`)
            .fontSize(12)
            .fontColor(this.baseUrl.trim().length > 0 ? Theme.TEXT_PRIMARY : Theme.WARNING)
            .width('100%')
          Text(`同步令牌：${this.tokenSaved ? '已配置' : '未配置'}　·　入库地址自动推导：${this.ingestBaseUrl.length > 0 ? this.ingestBaseUrl : '（随地址自动推导）'}`)
            .fontSize(10)
            .fontColor(this.tokenSaved ? Theme.SUCCESS : Theme.WARNING)
            .width('100%')
            .lineHeight(15)
          Text('地址与令牌统一在「设置 → 同步与令牌（犀照）」配置，本页及其他页面自动共用。')
            .fontSize(10)
            .fontColor(Theme.TEXT_TERTIARY)
            .width('100%')
            .lineHeight(15)
          Row({ space: 8 }) {
            Button('去设置统一配置')
              .layoutWeight(1)
              .height(40)
              .type(ButtonType.Capsule)
              .fontSize(12)
              .fontColor('#FFFFFF')
              .backgroundColor(Theme.QUANTUM_BLUE)
              .onClick((): void => { this.openUnifiedSettings(); })
            Button('测试连接')
              .layoutWeight(1)
              .height(40)
              .type(ButtonType.Capsule)
              .fontSize(12)
              .fontColor(Theme.QUANTUM_BLUE)
              .backgroundColor(Theme.GLASS_STRONG)
              .border({ width: 1, color: Theme.GLASS_BORDER })
              .enabled(this.configured)
              .onClick((): void => { this.checkConnection(); })
          }
          .width('100%')
          Text('每 1 秒 GET /agent/events?since=N 拉取增量；失败自动退避（1.5s→15s）；未配置令牌不轮询。')
            .fontSize(9)
            .fontColor(Theme.TEXT_TERTIARY)
            .width('100%')
        }
        .padding(14)
        .width('100%')
        .backgroundColor(Theme.GLASS_CARD)
        .backgroundBlurStyle(BlurStyle.Thin)
        .borderRadius(18)
        .border({ width: 1, color: Theme.GLASS_HIGHLIGHT })
        .shadow({ radius: 18, color: Theme.SHADOW, offsetY: 6 })

        // 案件
        Column({ space: 9 }) {
          Row() {
            Text('案件')
              .fontSize(14)
              .fontWeight(FontWeight.Medium)
              .fontColor(Theme.TEXT_PRIMARY)
            Text(this.cases.length > 0 ? ` · ${this.cases.length} 条` : '')
              .fontSize(10)
              .fontColor(Theme.TEXT_TERTIARY)
            Blank()
            if (this.loadingCases) {
              LoadingProgress()
                .width(16)
                .height(16)
                .color(Theme.QUANTUM_BLUE)
            } else {
              Text('刷新')
                .fontSize(11)
                .fontColor(this.configured ? Theme.QUANTUM_BLUE : Theme.TEXT_TERTIARY)
                .padding({ left: 10, right: 10, top: 6, bottom: 6 })
                .backgroundColor('rgba(47,107,255,0.10)')
                .borderRadius(10)
                .onClick((): void => {
                  if (this.configured) {
                    this.loadCases();
                  }
                })
            }
          }
          .width('100%')

          if (this.casesError.length > 0) {
            Text(`案件加载失败：${this.casesError}`)
              .fontSize(11)
              .fontColor(Theme.ERROR)
              .width('100%')
              .padding(10)
              .backgroundColor('rgba(239,68,68,0.08)')
              .borderRadius(10)
          }

          if (this.cases.length === 0) {
            Text(this.configured ? '后端暂未返回案件（/cases?limit=20）' : '配置直连后可加载桌面端案件列表')
              .fontSize(11)
              .fontColor(Theme.TEXT_TERTIARY)
              .width('100%')
          } else {
            Flex({ wrap: FlexWrap.Wrap, justifyContent: FlexAlign.Start, alignItems: ItemAlign.Start }) {
              ForEach(this.cases, (c: AgentCase) => {
                this.CaseChip(c)
              }, (c: AgentCase): string => c.id)
            }
            .width('100%')
          }

          if (this.selectedCaseId.length > 0) {
            Column({ space: 7 }) {
              Row() {
                Text(this.selectedCaseTitle)
                  .fontSize(12)
                  .fontWeight(FontWeight.Medium)
                  .fontColor(Theme.TEXT_PRIMARY)
                  .layoutWeight(1)
                  .maxLines(1)
                  .textOverflow({ overflow: TextOverflow.Ellipsis })
                Text(this.loadingOverview ? '加载中…' : '概要')
                  .fontSize(10)
                  .fontColor(this.loadingOverview ? Theme.WARNING : Theme.TEXT_TERTIARY)
              }
              .width('100%')
              if (this.overviewNote.length > 0) {
                Text(this.overviewNote)
                  .fontSize(10)
                  .fontColor(this.loadingOverview ? Theme.TEXT_TERTIARY : Theme.WARNING)
                  .width('100%')
                  .lineHeight(15)
              }
              ForEach(this.overviewFields, (f: AgentField) => {
                this.FieldRow(f)
              }, (f: AgentField): string => f.label)

              if (this.annotationsError.length > 0) {
                Text(this.annotationsError)
                  .fontSize(10)
                  .fontColor(Theme.WARNING)
                  .width('100%')
              } else if (this.annotations.length > 0) {
                Text(`场景标注 · ${this.annotations.length} 条`)
                  .fontSize(10)
                  .fontColor(Theme.TEXT_TERTIARY)
                  .width('100%')
                  .margin({ top: 2 })
                ForEach(this.annotations.slice(0, 3), (a: AgentAnnotation) => {
                  Row({ space: 6 }) {
                    Text(a.key)
                      .fontSize(9)
                      .fontColor(Theme.ACCENT_PURPLE)
                      .padding({ left: 6, right: 6, top: 2, bottom: 2 })
                      .backgroundColor('rgba(124,92,255,0.10)')
                      .borderRadius(7)
                      .maxLines(1)
                    Text(a.text)
                      .fontSize(10)
                      .fontColor(Theme.TEXT_SECONDARY)
                      .layoutWeight(1)
                      .maxLines(2)
                      .textOverflow({ overflow: TextOverflow.Ellipsis })
                  }
                  .width('100%')
                  .alignItems(VerticalAlign.Top)
                }, (a: AgentAnnotation): string => `${a.key}-${a.text}`)
              }

              // 案件记忆：按当前案件 + 关键词检索，点击条目填入提问框
              Column({ space: 6 }) {
                Row({ space: 6 }) {
                  Text('案件记忆')
                    .fontSize(12)
                    .fontWeight(FontWeight.Medium)
                    .fontColor(Theme.TEXT_PRIMARY)
                  Text('GET /agent/memory')
                    .fontSize(9)
                    .fontColor(Theme.TEXT_TERTIARY)
                  Blank()
                  Text(this.memoryLoading ? '检索中…' : '刷新')
                    .fontSize(10)
                    .fontColor(this.memoryLoading ? Theme.TEXT_TERTIARY : Theme.QUANTUM_BLUE)
                    .padding({ left: 8, right: 8, top: 4, bottom: 4 })
                    .backgroundColor(Theme.GLASS_CARD)
                    .borderRadius(8)
                    .onClick((): void => {
                      if (!this.memoryLoading) {
                        void this.loadMemories();
                      }
                    })
                }
                .width('100%')

                Row({ space: 6 }) {
                  TextInput({ placeholder: '记忆关键词（可留空检索全部）', text: this.memoryQuery })
                    .fontSize(11)
                    .height(36)
                    .borderRadius(10)
                    .backgroundColor(Theme.GLASS_CARD)
                    .layoutWeight(1)
                    .onChange((v: string): void => { this.memoryQuery = v; })
                    .onSubmit((): void => { void this.loadMemories(); })
                  Text('搜索')
                    .fontSize(11)
                    .fontColor('#FFFFFF')
                    .padding({ left: 10, right: 10, top: 7, bottom: 7 })
                    .backgroundColor(this.memoryLoading ? Theme.TEXT_TERTIARY : Theme.QUANTUM_BLUE)
                    .borderRadius(9)
                    .onClick((): void => {
                      if (!this.memoryLoading) {
                        void this.loadMemories();
                      }
                    })
                }
                .width('100%')

                if (this.memoryError.length > 0) {
                  Text(this.memoryError)
                    .fontSize(10)
                    .fontColor(Theme.WARNING)
                    .width('100%')
                    .lineHeight(15)
                } else if (this.memoryLoading && this.memories.length === 0) {
                  Row({ space: 6 }) {
                    LoadingProgress()
                      .width(14)
                      .height(14)
                      .color(Theme.QUANTUM_BLUE)
                    Text('正在检索案件记忆…')
                      .fontSize(10)
                      .fontColor(Theme.TEXT_TERTIARY)
                  }
                  .width('100%')
                } else if (this.memories.length === 0) {
                  Text('当前案件暂无匹配记忆（可修改关键词后检索）')
                    .fontSize(10)
                    .fontColor(Theme.TEXT_TERTIARY)
                    .width('100%')
                    .lineHeight(15)
                } else {
                  ForEach(this.memories, (m: AgentMemoryItem) => {
                    this.MemoryRow(m)
                  }, (m: AgentMemoryItem): string => m.id)
                  if (this.memoryNote.length > 0) {
                    Text(this.memoryNote)
                      .fontSize(9)
                      .fontColor(Theme.TEXT_TERTIARY)
                      .width('100%')
                  }
                  Text('点击记忆条目可填入提问框（不自动发送）')
                    .fontSize(9)
                    .fontColor(Theme.TEXT_TERTIARY)
                    .width('100%')
                }
              }
              .padding(9)
              .width('100%')
              .backgroundColor(Theme.GLASS_CARD)
              .borderRadius(12)
              .border({ width: 1, color: Theme.GLASS_BORDER })
            }
            .padding(10)
            .width('100%')
            .backgroundColor(Theme.GLASS_STRONG)
            .borderRadius(12)
            .border({ width: 1, color: Theme.GLASS_BORDER })
          }
        }
        .padding(14)
        .width('100%')
        .backgroundColor(Theme.GLASS_CARD)
        .backgroundBlurStyle(BlurStyle.Thin)
        .borderRadius(18)
        .border({ width: 1, color: Theme.GLASS_HIGHLIGHT })
        .shadow({ radius: 18, color: Theme.SHADOW, offsetY: 6 })

        // 文件入库
        Column({ space: 9 }) {
          Row() {
            Text('文件入库')
              .fontSize(14)
              .fontWeight(FontWeight.Medium)
              .fontColor(Theme.TEXT_PRIMARY)
            Text(this.ingestFiles.length > 0 ? ` · ${this.ingestFiles.length} 条` : '')
              .fontSize(10)
              .fontColor(Theme.TEXT_TERTIARY)
            Blank()
            if (this.loadingIngestList) {
              LoadingProgress()
                .width(16)
                .height(16)
                .color(Theme.ENERGY_CYAN)
            } else {
              Text('刷新')
                .fontSize(11)
                .fontColor(this.configured && this.selectedCaseId.length > 0
                  ? Theme.QUANTUM_BLUE : Theme.TEXT_TERTIARY)
                .padding({ left: 10, right: 10, top: 6, bottom: 6 })
                .backgroundColor('rgba(47,107,255,0.10)')
                .borderRadius(10)
                .onClick((): void => {
                  if (this.configured && this.selectedCaseId.length > 0) {
                    this.loadIngestFiles();
                  }
                })
            }
          }
          .width('100%')

          Text(`卷宗、PDF、PPTX/DOCX/XLSX、CSV、HTML、MD、TXT、照片、视频等原样直传后端解析与智能分类，单文件上限 ${agentFormatBytes(AGENT_MAX_INGEST_BYTES)}。`)
            .fontSize(10)
            .fontColor(Theme.TEXT_TERTIARY)
            .width('100%')
            .lineHeight(15)

          Text(this.selectedCaseId.length > 0 ? `入库至：${this.caseLabel()}` : '请先在上方“案件”中选择一个案件')
            .fontSize(10)
            .fontColor(this.selectedCaseId.length > 0 ? Theme.QUANTUM_BLUE : Theme.WARNING)
            .width('100%')

          Row({ space: 8 }) {
            Button(this.ingestBusy ? '入库中…' : '选择文件')
              .layoutWeight(1)
              .height(40)
              .type(ButtonType.Capsule)
              .fontSize(12)
              .fontColor('#FFFFFF')
              .backgroundColor(this.ingestBusy ? Theme.TEXT_TERTIARY : Theme.ENERGY_CYAN)
              .enabled(!this.ingestBusy)
              .onClick((): void => { this.pickDocumentAndIngest(); })
            Button('拍照入库')
              .layoutWeight(1)
              .height(40)
              .type(ButtonType.Capsule)
              .fontSize(12)
              .fontColor(Theme.ENERGY_CYAN)
              .backgroundColor(Theme.GLASS_STRONG)
              .border({ width: 1, color: Theme.GLASS_BORDER })
              .enabled(!this.ingestBusy)
              .onClick((): void => { this.captureAndIngest(); })
            Button('相册照片')
              .layoutWeight(1)
              .height(40)
              .type(ButtonType.Capsule)
              .fontSize(12)
              .fontColor(Theme.ENERGY_CYAN)
              .backgroundColor(Theme.GLASS_STRONG)
              .border({ width: 1, color: Theme.GLASS_BORDER })
              .enabled(!this.ingestBusy)
              .onClick((): void => { this.pickPhotoAndIngest(); })
          }
          .width('100%')

          if (this.ingestBusy) {
            Row({ space: 8 }) {
              LoadingProgress()
                .width(18)
                .height(18)
                .color(Theme.ENERGY_CYAN)
              Text(this.ingestStage.length > 0 ? this.ingestStage : '正在入库…')
                .fontSize(10)
                .fontColor(Theme.TEXT_SECONDARY)
                .layoutWeight(1)
                .maxLines(2)
                .textOverflow({ overflow: TextOverflow.Ellipsis })
            }
            .width('100%')
          }

          if (this.ingestError.length > 0) {
            Text(this.ingestError)
              .fontSize(11)
              .fontColor(Theme.ERROR)
              .width('100%')
              .padding(10)
              .backgroundColor('rgba(239,68,68,0.08)')
              .borderRadius(10)
              .lineHeight(16)
          }
          if (this.ingestNotice.length > 0) {
            Text(this.ingestNotice)
              .fontSize(11)
              .fontColor(Theme.SUCCESS)
              .width('100%')
              .padding(10)
              .backgroundColor('rgba(16,185,129,0.08)')
              .borderRadius(10)
              .lineHeight(16)
          }

          if (this.ingestLast !== null) {
            this.IngestResultCard('本次入库结果', this.ingestLast)
          }

          if (this.ingestListError.length > 0) {
            Text(this.ingestListError)
              .fontSize(10)
              .fontColor(Theme.WARNING)
              .width('100%')
              .lineHeight(15)
          }

          if (this.ingestDetailError.length > 0) {
            Text(this.ingestDetailError)
              .fontSize(10)
              .fontColor(Theme.WARNING)
              .width('100%')
              .lineHeight(15)
          }

          if (this.ingestDetail !== null) {
            Column({ space: 4 }) {
              Row() {
                Text('文件详情')
                  .fontSize(10)
                  .fontColor(Theme.ENERGY_CYAN)
                Blank()
                if (this.ingestDetailBusy) {
                  Text('加载中…')
                    .fontSize(9)
                    .fontColor(Theme.TEXT_TERTIARY)
                }
              }
              .width('100%')
              this.IngestResultCard('', this.ingestDetail)
            }
            .alignItems(HorizontalAlign.Start)
            .padding(10)
            .width('100%')
            .backgroundColor(Theme.GLASS_STRONG)
            .borderRadius(12)
            .border({ width: 1, color: Theme.GLASS_BORDER })
          }

          Text(this.ingestFiles.length > 0 ? '已入库文件（点击查看摘要与关联）' : '')
            .fontSize(10)
            .fontColor(Theme.TEXT_TERTIARY)
            .width('100%')
            .margin({ top: 2 })

          if (this.ingestFiles.length === 0) {
            Text(this.configured
              ? (this.selectedCaseId.length > 0
                ? '当前案件暂无入库文件（GET /ingest/list?case_id=）'
                : '选择案件后加载已入库文件')
              : '配置直连后可查看已入库文件')
              .fontSize(11)
              .fontColor(Theme.TEXT_TERTIARY)
              .width('100%')
              .lineHeight(16)
          } else {
            ForEach(this.ingestFiles, (f: AgentIngestFile) => {
              this.IngestRow(f)
            }, (f: AgentIngestFile): string => `${f.id}-${f.status}`)
          }
        }
        .padding(14)
        .width('100%')
        .backgroundColor(Theme.GLASS_CARD)
        .backgroundBlurStyle(BlurStyle.Thin)
        .borderRadius(18)
        .border({ width: 1, color: Theme.GLASS_HIGHLIGHT })
        .shadow({ radius: 18, color: Theme.SHADOW, offsetY: 6 })

        // 聊天
        Column({ space: 9 }) {
          Row({ space: 8 }) {
            Text('与犀照对话')
              .fontSize(14)
              .fontWeight(FontWeight.Medium)
              .fontColor(Theme.TEXT_PRIMARY)
            Text(this.caseLabel())
              .fontSize(9)
              .fontColor(this.selectedCaseId.length > 0 ? Theme.QUANTUM_BLUE : Theme.TEXT_TERTIARY)
              .maxLines(1)
              .textOverflow({ overflow: TextOverflow.Ellipsis })
              .constraintSize({ maxWidth: 150 })
            Blank()
            if (this.messages.length > 0) {
              if (this.chatClearConfirm) {
                Text('确认清空')
                  .fontSize(10)
                  .fontColor(Theme.ERROR)
                  .padding({ left: 8, right: 8, top: 4, bottom: 4 })
                  .backgroundColor('rgba(239,68,68,0.08)')
                  .borderRadius(8)
                  .onClick((): void => { this.clearChatHistory(); })
                Text('取消')
                  .fontSize(10)
                  .fontColor(Theme.TEXT_SECONDARY)
                  .onClick((): void => { this.chatClearConfirm = false; })
              } else {
                Text('清空')
                  .fontSize(10)
                  .fontColor(Theme.TEXT_SECONDARY)
                  .padding({ left: 8, right: 8, top: 4, bottom: 4 })
                  .backgroundColor(Theme.GLASS_STRONG)
                  .borderRadius(8)
                  .onClick((): void => { this.chatClearConfirm = true; })
              }
            }
          }
          .width('100%')

          List({ space: 8, scroller: this.chatScroller }) {
            if (this.messages.length === 0) {
              ListItem() {
                Text('输入问题发送到桌面 Agent；当前案件 ID 会随消息一并传递。')
                  .fontSize(11)
                  .fontColor(Theme.TEXT_TERTIARY)
                  .width('100%')
                  .lineHeight(16)
              }
            }
            LazyForEach(this.messagesDS, (m: AgentChatMessage) => {
              ListItem() {
                this.ChatBubble(m)
              }
            }, (m: AgentChatMessage): string => `${m.id}`)
          }
          .width('100%')
          .height(236)
          .scrollBar(BarState.Off)
          .padding(6)
          .backgroundColor(Theme.GLASS_STRONG)
          .borderRadius(12)
          .border({ width: 1, color: Theme.GLASS_BORDER })

          Row({ space: 8 }) {
            TextInput({ placeholder: '向犀照 Agent 提问…', text: this.chatInput })
              .fontSize(12)
              .height(42)
              .borderRadius(12)
              .backgroundColor(Theme.GLASS_STRONG)
              .layoutWeight(1)
              .onChange((v: string): void => { this.chatInput = v; })
              .onSubmit((): void => { this.sendChat(); })
            Button(this.sending ? '发送中…' : '发送')
              .height(42)
              .constraintSize({ minWidth: 70 })
              .type(ButtonType.Capsule)
              .fontSize(12)
              .fontColor('#FFFFFF')
              .backgroundColor(this.configured && !this.sending ? Theme.QUANTUM_BLUE : Theme.TEXT_TERTIARY)
              .enabled(this.configured && !this.sending)
              .onClick((): void => { this.sendChat(); })
          }
          .width('100%')
          Text('POST /agent/chat · 后端回复原样展示，不做本地改写')
            .fontSize(9)
            .fontColor(Theme.TEXT_TERTIARY)
            .width('100%')
        }
        .padding(14)
        .width('100%')
        .backgroundColor(Theme.GLASS_CARD)
        .backgroundBlurStyle(BlurStyle.Thin)
        .borderRadius(18)
        .border({ width: 1, color: Theme.GLASS_HIGHLIGHT })
        .shadow({ radius: 18, color: Theme.SHADOW, offsetY: 6 })

        // 眼睛
        Column({ space: 9 }) {
          Row() {
            Text('眼睛 · 场景分析')
              .fontSize(14)
              .fontWeight(FontWeight.Medium)
              .fontColor(Theme.TEXT_PRIMARY)
            Blank()
            Text(this.caseLabel())
              .fontSize(9)
              .fontColor(this.selectedCaseId.length > 0 ? Theme.ACCENT_PURPLE : Theme.TEXT_TERTIARY)
              .maxLines(1)
              .textOverflow({ overflow: TextOverflow.Ellipsis })
              .constraintSize({ maxWidth: 150 })
          }
          .width('100%')

          Text('调用系统相机拍摄现场画面，上传桌面视觉服务做真实场景分析。')
            .fontSize(10)
            .fontColor(Theme.TEXT_TERTIARY)
            .width('100%')
            .lineHeight(15)

          Button(this.visionBusy ? '正在分析…' : '调用相机分析')
            .width('100%')
            .height(44)
            .type(ButtonType.Capsule)
            .fontSize(13)
            .fontColor('#FFFFFF')
            .backgroundColor(this.configured && !this.visionBusy ? Theme.ACCENT_PURPLE : Theme.TEXT_TERTIARY)
            .enabled(this.configured && !this.visionBusy)
            .shadow({ radius: 14, color: 'rgba(124,92,255,0.24)', offsetY: 5 })
            .onClick((): void => { this.captureAndAnalyze(); })

          if (this.visionImageUri.length > 0) {
            Image(this.visionImageUri)
              .width('100%')
              .height(180)
              .objectFit(ImageFit.Cover)
              .borderRadius(12)
          }

          if (this.visionBusy) {
            Row({ space: 8 }) {
              LoadingProgress()
                .width(18)
                .height(18)
                .color(Theme.ACCENT_PURPLE)
              Text('照片已上传，等待后端 /vision/analyze 返回…')
                .fontSize(10)
                .fontColor(Theme.TEXT_SECONDARY)
                .layoutWeight(1)
            }
            .width('100%')
          }

          if (this.visionText.length > 0) {
            Column({ space: 4 }) {
              Text('后端分析结果')
                .fontSize(9)
                .fontColor(Theme.ACCENT_PURPLE)
              Text(this.visionText)
                .fontSize(12)
                .fontColor(Theme.TEXT_PRIMARY)
                .lineHeight(18)
                .width('100%')
            }
            .alignItems(HorizontalAlign.Start)
            .padding(10)
            .width('100%')
            .backgroundColor('rgba(124,92,255,0.08)')
            .borderRadius(12)
          }

          if (this.visionError.length > 0) {
            Text(this.visionError)
              .fontSize(11)
              .fontColor(Theme.ERROR)
              .width('100%')
              .padding(10)
              .backgroundColor('rgba(239,68,68,0.08)')
              .borderRadius(10)
              .lineHeight(16)
          }

          Text('失败或视觉服务未配置时只显示后端原因；本页不会生成任何本地分析结果。')
            .fontSize(9)
            .fontColor(Theme.TEXT_TERTIARY)
            .width('100%')
        }
        .padding(14)
        .width('100%')
        .backgroundColor(Theme.GLASS_CARD)
        .backgroundBlurStyle(BlurStyle.Thin)
        .borderRadius(18)
        .border({ width: 1, color: Theme.GLASS_HIGHLIGHT })
        .shadow({ radius: 18, color: Theme.SHADOW, offsetY: 6 })

        // 实时事件
        Column({ space: 8 }) {
          Row() {
            Text('实时事件')
              .fontSize(14)
              .fontWeight(FontWeight.Medium)
              .fontColor(Theme.TEXT_PRIMARY)
            Text(this.events.length > 0 ? ` · ${this.events.length} 条` : '')
              .fontSize(10)
              .fontColor(Theme.TEXT_TERTIARY)
            Blank()
            Text(`since ${this.lastSeq}`)
              .fontSize(9)
              .fontColor(Theme.TEXT_TERTIARY)
          }
          .width('100%')

          if (this.pollError.length > 0) {
            Text(`事件轮询异常：${this.pollError}`)
              .fontSize(10)
              .fontColor(Theme.WARNING)
              .width('100%')
              .padding(9)
              .backgroundColor('rgba(245,158,11,0.10)')
              .borderRadius(10)
              .lineHeight(15)
          }

          if (this.events.length === 0) {
            Text(this.configured
              ? '暂无事件。保持本页打开，每 1 秒拉取一次增量事件。'
              : '配置直连后开始接收 recon.synced / scene.annotation / agent.reply 等事件。')
              .fontSize(11)
              .fontColor(Theme.TEXT_TERTIARY)
              .width('100%')
              .lineHeight(16)
          } else {
            ForEach(this.events, (ev: AgentEvent) => {
              this.EventRow(ev)
            }, (ev: AgentEvent, index: number): string => `${index}-${ev.seq}-${ev.type}`)
          }
        }
        .padding(14)
        .width('100%')
        .backgroundColor(Theme.GLASS_CARD)
        .backgroundBlurStyle(BlurStyle.Thin)
        .borderRadius(18)
        .border({ width: 1, color: Theme.GLASS_HIGHLIGHT })
        .shadow({ radius: 18, color: Theme.SHADOW, offsetY: 6 })

        Text('所有请求均直连你填写的桌面地址；未配置时本页不会发起网络请求。')
          .fontSize(9)
          .fontColor(Theme.TEXT_TERTIARY)
          .width('100%')
          .margin({ top: 2, bottom: 18 })
      }
      .padding(14)
      .width('100%')
    }
    .width('100%')
    .height('100%')
    .scrollBar(BarState.Off)
    .backgroundColor(Theme.BG_DEEP)
  }

  @Builder
  CaseChip(c: AgentCase) {
    Column({ space: 4 }) {
      Row({ space: 6 }) {
        Text(c.caseNo.length > 0 ? c.caseNo : c.id)
          .fontSize(11)
          .fontWeight(FontWeight.Medium)
          .fontColor(this.selectedCaseId === c.id ? Theme.QUANTUM_BLUE : Theme.TEXT_PRIMARY)
          .maxLines(1)
          .textOverflow({ overflow: TextOverflow.Ellipsis })
          .layoutWeight(1)
        if (c.status.length > 0) {
          Text(c.status)
            .fontSize(8)
            .fontColor(Theme.TEXT_TERTIARY)
            .maxLines(1)
        }
      }
      .width('100%')
      Text(c.title.length > 0 ? c.title : '（无标题）')
        .fontSize(10)
        .fontColor(Theme.TEXT_SECONDARY)
        .maxLines(2)
        .textOverflow({ overflow: TextOverflow.Ellipsis })
        .width('100%')
    }
    .alignItems(HorizontalAlign.Start)
    .width(168)
    .margin({ right: 8, bottom: 8 })
    .padding(10)
    .backgroundColor(this.selectedCaseId === c.id ? 'rgba(47,107,255,0.10)' : Theme.GLASS_STRONG)
    .borderRadius(12)
    .border({
      width: 1,
      color: this.selectedCaseId === c.id ? Theme.QUANTUM_BLUE : Theme.GLASS_BORDER
    })
    .onClick((): void => { this.selectCase(c); })
  }

  @Builder
  FieldRow(f: AgentField) {
    Row({ space: 8 }) {
      Text(f.label)
        .fontSize(10)
        .fontColor(Theme.TEXT_TERTIARY)
        .width(74)
        .maxLines(2)
      Text(f.value)
        .fontSize(11)
        .fontColor(Theme.TEXT_PRIMARY)
        .layoutWeight(1)
        .maxLines(4)
        .textOverflow({ overflow: TextOverflow.Ellipsis })
    }
    .width('100%')
    .alignItems(VerticalAlign.Top)
  }

  @Builder
  ChatBubble(m: AgentChatMessage) {
    Row() {
      if (m.role === 'user') {
        Blank()
      }
      Column({ space: 3 }) {
        Text(m.text)
          .fontSize(12)
          .fontColor(m.role === 'error' ? Theme.ERROR : Theme.TEXT_PRIMARY)
          .lineHeight(17)
          .width('100%')
        Text(`${m.role === 'user' ? '我' : (m.role === 'agent' ? '犀照' : '系统')} · ${this.clock(m.ts)}`)
          .fontSize(8)
          .fontColor(Theme.TEXT_TERTIARY)
          .width('100%')
      }
      .alignItems(HorizontalAlign.Start)
      .constraintSize({ maxWidth: '82%' })
      .padding({ left: 11, right: 11, top: 8, bottom: 8 })
      .backgroundColor(m.role === 'user'
        ? 'rgba(47,107,255,0.12)'
        : (m.role === 'error' ? 'rgba(239,68,68,0.08)' : Theme.GLASS_STRONG))
      .borderRadius(13)
      .border({ width: 1, color: m.role === 'user' ? 'rgba(47,107,255,0.22)' : Theme.GLASS_BORDER })
      if (m.role !== 'user') {
        Blank()
      }
    }
    .width('100%')
  }

  private ingestStatusColor(status: string): string {
    const s: string = status.toLowerCase();
    if (s === 'error' || s === 'failed' || s === 'fail') {
      return Theme.ERROR;
    }
    if (s === 'ok' || s === 'success' || s === 'succeeded' || s === 'done') {
      return Theme.SUCCESS;
    }
    return Theme.TEXT_TERTIARY;
  }

  @Builder
  IngestRow(f: AgentIngestFile) {
    Column({ space: 4 }) {
      Row({ space: 6 }) {
        Text(f.kind.length > 0 ? f.kind.toUpperCase() : 'FILE')
          .fontSize(8)
          .fontWeight(FontWeight.Medium)
          .fontColor(Theme.ENERGY_CYAN)
          .padding({ left: 6, right: 6, top: 2, bottom: 2 })
          .backgroundColor('rgba(6,182,212,0.10)')
          .borderRadius(7)
          .maxLines(1)
        Text(f.title.length > 0 ? f.title : (f.id.length > 0 ? f.id : '（无标题）'))
          .fontSize(11)
          .fontWeight(FontWeight.Medium)
          .fontColor(Theme.TEXT_PRIMARY)
          .layoutWeight(1)
          .maxLines(1)
          .textOverflow({ overflow: TextOverflow.Ellipsis })
        Text(f.sizeBytes > 0 ? agentFormatBytes(f.sizeBytes) : '')
          .fontSize(8)
          .fontColor(Theme.TEXT_TERTIARY)
        Text(f.status.length > 0 ? f.status : '未知状态')
          .fontSize(9)
          .fontColor(this.ingestStatusColor(f.status))
          .maxLines(1)
      }
      .width('100%')

      Text(f.error.length > 0 ? f.error
        : (f.summary.length > 0 ? f.summary : '后端未返回摘要'))
        .fontSize(10)
        .fontColor(f.error.length > 0 ? Theme.ERROR : Theme.TEXT_SECONDARY)
        .width('100%')
        .maxLines(2)
        .textOverflow({ overflow: TextOverflow.Ellipsis })
        .lineHeight(15)

      Row({ space: 5 }) {
        Text('关联')
          .fontSize(8)
          .fontColor(Theme.TEXT_TERTIARY)
        Text(this.ingestLinkedText(f))
          .fontSize(9)
          .fontColor(f.linkedModule.length > 0 ? Theme.QUANTUM_BLUE : Theme.TEXT_TERTIARY)
          .maxLines(1)
          .textOverflow({ overflow: TextOverflow.Ellipsis })
          .layoutWeight(1)
        Text('详情 ›')
          .fontSize(8)
          .fontColor(Theme.TEXT_TERTIARY)
      }
      .width('100%')
    }
    .alignItems(HorizontalAlign.Start)
    .padding(10)
    .width('100%')
    .backgroundColor(Theme.GLASS_STRONG)
    .borderRadius(12)
    .border({ width: 1, color: Theme.GLASS_BORDER })
    .onClick((): void => { this.openIngestDetail(f); })
  }

  @Builder
  IngestResultCard(label: string, f: AgentIngestFile | null) {
    if (f !== null) {
      Column({ space: 5 }) {
        if (label.length > 0) {
          Text(label)
            .fontSize(9)
            .fontColor(Theme.ENERGY_CYAN)
            .width('100%')
        }
        Row({ space: 6 }) {
          Text(f.kind.length > 0 ? f.kind.toUpperCase() : 'FILE')
            .fontSize(8)
            .fontWeight(FontWeight.Medium)
            .fontColor(Theme.ENERGY_CYAN)
            .padding({ left: 6, right: 6, top: 2, bottom: 2 })
            .backgroundColor('rgba(6,182,212,0.10)')
            .borderRadius(7)
          Text(f.title.length > 0 ? f.title : (f.id.length > 0 ? f.id : '（无标题）'))
            .fontSize(12)
            .fontWeight(FontWeight.Medium)
            .fontColor(Theme.TEXT_PRIMARY)
            .layoutWeight(1)
            .maxLines(2)
            .textOverflow({ overflow: TextOverflow.Ellipsis })
          Text(f.status.length > 0 ? f.status : '未知状态')
            .fontSize(9)
            .fontColor(this.ingestStatusColor(f.status))
        }
        .width('100%')
        .alignItems(VerticalAlign.Top)

        Text(f.summary.length > 0 ? f.summary : '（后端未返回摘要）')
          .fontSize(11)
          .fontColor(Theme.TEXT_PRIMARY)
          .width('100%')
          .lineHeight(17)

        Text(this.ingestResultMeta(f))
          .fontSize(10)
          .fontColor(f.linkedModule.length > 0 ? Theme.QUANTUM_BLUE : Theme.TEXT_TERTIARY)
          .width('100%')

        if (f.id.length > 0) {
          Text(`文件 ID：${f.id}`)
            .fontSize(9)
            .fontColor(Theme.TEXT_TERTIARY)
            .width('100%')
            .maxLines(1)
            .textOverflow({ overflow: TextOverflow.Ellipsis })
        }
        if (f.error.length > 0) {
          Text(f.error)
            .fontSize(10)
            .fontColor(Theme.ERROR)
            .width('100%')
            .lineHeight(15)
        }
      }
      .alignItems(HorizontalAlign.Start)
      .padding(10)
      .width('100%')
      .backgroundColor('rgba(6,182,212,0.05)')
      .borderRadius(12)
      .border({ width: 1, color: 'rgba(6,182,212,0.20)' })
    }
  }

  @Builder
  EventRow(ev: AgentEvent) {
    Column({ space: 4 }) {
      Row({ space: 7 }) {
        Text(agentEventLabel(ev.type))
          .fontSize(9)
          .fontWeight(FontWeight.Medium)
          .fontColor(Theme.ENERGY_CYAN)
          .padding({ left: 7, right: 7, top: 2, bottom: 2 })
          .backgroundColor('rgba(6,182,212,0.10)')
          .borderRadius(7)
        Text(ev.type)
          .fontSize(9)
          .fontColor(Theme.TEXT_TERTIARY)
          .maxLines(1)
          .textOverflow({ overflow: TextOverflow.Ellipsis })
          .layoutWeight(1)
        if (ev.seq > 0) {
          Text(`#${ev.seq}`)
            .fontSize(8)
            .fontColor(Theme.TEXT_TERTIARY)
        }
        Text(agentFormatTime(ev.createdAt).length > 0 ? agentFormatTime(ev.createdAt) : '--:--:--')
          .fontSize(8)
          .fontColor(Theme.TEXT_TERTIARY)
      }
      .width('100%')
      Text(agentEventSummary(ev))
        .fontSize(11)
        .fontColor(Theme.TEXT_SECONDARY)
        .lineHeight(16)
        .width('100%')
        .maxLines(3)
        .textOverflow({ overflow: TextOverflow.Ellipsis })
    }
    .alignItems(HorizontalAlign.Start)
    .padding(10)
    .width('100%')
    .backgroundColor(Theme.GLASS_STRONG)
    .borderRadius(12)
    .border({ width: 1, color: Theme.GLASS_BORDER })
    .transition(TransitionEffect.OPACITY.animation(Motion.enter()))
  }

  @Builder
  MemoryRow(m: AgentMemoryItem) {
    Column({ space: 4 }) {
      Row({ space: 6 }) {
        Text(agentMemoryKindLabel(m.kind))
          .fontSize(9)
          .fontColor(Theme.ACCENT_PURPLE)
          .padding({ left: 6, right: 6, top: 2, bottom: 2 })
          .backgroundColor(Theme.HALO_PURPLE)
          .borderRadius(7)
          .maxLines(1)
        Text(m.title.length > 0 ? m.title : '（无标题记忆）')
          .fontSize(11)
          .fontWeight(FontWeight.Medium)
          .fontColor(Theme.TEXT_PRIMARY)
          .layoutWeight(1)
          .maxLines(1)
          .textOverflow({ overflow: TextOverflow.Ellipsis })
        if (agentFormatDateTime(m.createdAt).length > 0) {
          Text(agentFormatDateTime(m.createdAt))
            .fontSize(8)
            .fontColor(Theme.TEXT_TERTIARY)
        }
      }
      .width('100%')
      if (m.content.length > 0) {
        Text(m.content)
          .fontSize(10)
          .fontColor(Theme.TEXT_SECONDARY)
          .lineHeight(15)
          .width('100%')
          .maxLines(2)
          .textOverflow({ overflow: TextOverflow.Ellipsis })
      }
    }
    .alignItems(HorizontalAlign.Start)
    .padding(8)
    .width('100%')
    .backgroundColor(Theme.GLASS_STRONG)
    .borderRadius(10)
    .border({ width: 1, color: Theme.GLASS_BORDER })
    .onClick((): void => { this.pickMemory(m); })
  }
}
