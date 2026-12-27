// 会议工作台：实时录音 / 波形 / 字幕 / 实时思维图 / 流式纪要 / 会中交互。
// 内容驱动：思维图与纪要直接绑定黑板，随发言增量更新；宽屏双栏、窄屏分段。
import {
  UtteranceBlock, MeetingState, MindNode, ChunkSummary, MeetingMinutes
} from '../data/Models';
import { Theme } from '../theme/Theme';
import { Animations } from '../theme/Animations';
import { meetingContext } from '../agents/MeetingContext';
import { agentBus } from '../agents/AgentBus';
import { eventBus, Topics } from '../common/EventBus';
import { Breakpoint, BreakpointUtil } from '../common/BreakpointUtil';
import { micCapturer } from '../speech/MicCapturer';
import { speechAdapter } from '../speech/SpeechAdapter';
import { WaveParticle } from '../components/WaveParticle';
import { LiveTranscript } from '../components/LiveTranscript';
import { InteractionPanel } from '../components/InteractionPanel';
import { UploadPanel } from '../components/UploadPanel';
import { MindMapView } from '../components/MindMapView';
import { MinutesCard } from '../components/MinutesCard';
import { PageHeader } from '../components/PageHeader';
import { CasePicker } from '../components/CasePicker';
import { ScreenVision, ScreenCaptureResult } from '../vision/ScreenVision';
import { continuousVision, VisionStartResult } from '../vision/ContinuousVision';
import { common } from '@kit.AbilityKit';
import { promptAction } from '@kit.ArkUI';
import { presenceReporter } from '../common/PresenceReporter';
import { Haptic } from '../common/Haptic';
import { DistributedDevices, NearbyDevice } from '../common/DistributedDevices';
import { PermissionService } from '../common/PermissionService';
import { VideoImportPanel } from '../components/VideoImportPanel';
import { MultiSourcePanel } from '../components/MultiSourcePanel';
import { Clipboard } from '../common/Clipboard';
import { BusinessError } from '@kit.BasicServicesKit';
import { agentRepo } from '../agent/AgentRepository';
import { agentClient } from '../agent/AgentClient';
import { AgentCase, AgentTodo, agentErrorMessage, agentTodoIsOpen, agentTodoPriorityLabel, agentTodoStatusLabel } from '../agent/AgentTypes';
import { apiConfigSync } from '../agent/ApiConfigSync';
import { backgroundTaskGuard } from '../speech/BackgroundTaskGuard';
import { meetingRepo, MeetingMeta } from '../data/MeetingRepository';
import {
  MEETING_TEMPLATES, MeetingTemplateOption, getMeetingTemplate, setMeetingTemplate
} from '../components/MeetingTemplateUtil';
import { QcAlertPanel } from '../components/QcAlertPanel';
import { qcEngine } from '../qc/QcEngine';
import { FileUtil } from '../common/FileUtil';
import { stepReporter, refs1 } from '../common/StepReporter';
import { SimpleDataSource } from '../common/SimpleDataSource';

interface MeetingHistoryRecord {
  id: string;
  title: string;
  createdAt: number;
  durationMs: number;
  caseId: string;
  caseTitle: string;
}

interface MeetingHistoryGroup {
  title: string;
  items: MeetingHistoryRecord[];
}

@Component
export struct MeetingPage {
  @State private utterances: UtteranceBlock[] = [];
  @State private graphNodes: MindNode[] = [];
  @State private summaries: ChunkSummary[] = [];
  // 实时纪要数据源：与 summaries 同步，宽/窄屏两个 List 共用同一数据源（互斥渲染）
  private summaryDS: SimpleDataSource<ChunkSummary> = new SimpleDataSource<ChunkSummary>();
  @State private minutes: MeetingMinutes | null = null;
  @State private partial: string = '';
  @State private state: MeetingState = MeetingState.IDLE;
  @State private elapsedMs: number = 0;
  @State private energy: number = 0.25;
  @State private backend: string = '';
  @State private title: string = '新的会议';
  @State private showUpload: boolean = false;
  @State private bp: Breakpoint = 'xs';
  @State private insightTab: number = 0;
  @State private pane: number = 0;
  @State private appeared: boolean = false;
  @State private dots: number = 0;
  @State private scanning: boolean = false;
  @State private screenText: string = '';
  @State private sceneFull: string = '';
  @State private nearby: NearbyDevice[] = [];
  @State private agentStatus: string = '';
  @State private lastError: string = '';
  @State private lastScanPath: string = '';
  @State private showVideoImport: boolean = false;
  @State private showMultiImport: boolean = false;
  @State private showImportMenu: boolean = false;
  @State private suggestions: string[] = [];
  @State private continuous: boolean = false;
  @State private visionStarting: boolean = false;
  @State private lensLabel: string = '';
  @State private wantContinuous: boolean = false;
  @State private previewSurface: string = '';
  @State private previewRatio: number = 16 / 9;
  @State private caseOptions: AgentCase[] = [];
  @State private casePick: number = 0;
  @State private winH: number = 800;
  @State private query: string = '';
  @State private template: string = 'general';
  @State private currentCaseLabel: string = '';
  @State private historyGroups: MeetingHistoryGroup[] = [];
  @State private showHistory: boolean = false;
  @State private historyLoading: boolean = false;
  @State private offlineMode: boolean = false;
  // 办案待办（桌面 Agent 任务清单 GET/POST /agent/todos）
  @State private todos: AgentTodo[] = [];
  @State private todoLoading: boolean = false;
  @State private todoError: string = '';
  @State private todoShowAll: boolean = false;
  @State private todoUpdatingId: string = '';
  @State private todoCaseId: string = '';

  private timer: number = -1;
  private camController: XComponentController = new XComponentController();
  private lastCriticalTipAt: number = 0;
  private micStarting: boolean = false;
  /** 仅录音模式保存的 16k WAV 路径（ASR 完全不可用时） */
  private recordOnlyPath: string = '';

  private partialSub: (p: Record<string, Object>) => void = (p): void => {
    this.partial = (p['text'] as string) ?? '';
  };
  private finalSub: (p: Record<string, Object>) => void = (): void => {
    this.refresh();
    const dv: Record<string, Object> = {};
    dv['utterances'] = meetingContext.utterances.length;
    this.trackVoice('recognized', 'ok', dv);
  };
  private chunkSub: (p: Record<string, Object>) => void = (): void => { this.refresh(); };
  private graphSub: (p: Record<string, Object>) => void = (): void => {
    this.graphNodes = meetingContext.graphNodes.slice();
  };
  /** 同步实时纪要状态与数据源，保证 LazyForEach 刷新 */
  private applySummaries(list: ChunkSummary[]): void {
    this.summaries = list;
    this.summaryDS.setData(list);
  }
  private summarySub: (p: Record<string, Object>) => void = (): void => {
    this.applySummaries(meetingContext.summaries.slice());
    this.updateSuggestions();
  };
  private minutesSub: (p: Record<string, Object>) => void = (): void => {
    this.minutes = meetingContext.minutes;
    this.nearby = DistributedDevices.list();
  };
  private contextSub: (p: Record<string, Object>) => void = (p): void => {
    const s = p['state'] as MeetingState | undefined;
    if (s !== undefined) {
      this.state = s;
    }
    const b = p['asrBackend'] as string | undefined;
    if (b !== undefined) {
      this.backend = b;
      if (this.state === MeetingState.RECORDING) {
        // 云端/端侧切换：同步外部麦克风采集状态（端侧 CoreSpeechKit 自带采集）
        void this.ensureMicForBackend();
      }
    }
    const off = p['offlineMode'] as boolean | undefined;
    if (off !== undefined) {
      this.offlineMode = off;
    }
    const notice = p['notice'] as string | undefined;
    if (notice !== undefined && notice.length > 0) {
      promptAction.showToast({ message: notice });
    }
    this.syncCasePick();
    this.currentCaseLabel = meetingContext.caseTitle;
    this.template = getMeetingTemplate();
    // 实时校对完成：刷新字幕引用以显示修正后的文本
    if (p['transcriptUpdated'] !== undefined) {
      this.refresh();
    }
    // 异步快照恢复完成：同步字幕/思维图/纪要/标题/时长/状态，避免页面停留在初始空白
    if (p['restored'] === true) {
      this.utterances = meetingContext.utterances.slice();
      this.graphNodes = meetingContext.graphNodes.slice();
      this.applySummaries(meetingContext.summaries.slice());
      this.minutes = meetingContext.minutes;
      this.partial = '';
      const rm = meetingContext.meeting;
      if (rm !== null) {
        this.title = rm.title.length > 0 ? rm.title : '新的会议';
        this.elapsedMs = rm.durationMs > 0 ? rm.durationMs : 0;
        this.state = rm.state === MeetingState.DELIVERED ? MeetingState.DELIVERED : MeetingState.IDLE;
      }
      this.template = getMeetingTemplate();
      this.currentCaseLabel = meetingContext.caseTitle;
      this.syncCasePick();
      this.updateSuggestions();
      void this.loadTodos();
    }
  };
  /** 案件切换事件：同步案件下拉序号与已选标签 */
  private caseChangedSub: (p: Record<string, Object>) => void = (): void => {
    this.syncCasePick();
    this.currentCaseLabel = meetingContext.caseTitle;
    // 关联案件变化后刷新该案件的办案待办（失败静默显示在卡片内，不影响主流程）
    void this.loadTodos();
  };

  /** 按当前关联案件拉取桌面 Agent 任务清单（limit=20，未完成优先由后端排序） */
  private async loadTodos(): Promise<void> {
    const caseId: string = meetingContext.caseId.trim();
    if (caseId.length === 0) {
      this.todos = [];
      this.todoError = '';
      this.todoCaseId = '';
      this.todoLoading = false;
      return;
    }
    this.todoLoading = true;
    this.todoError = '';
    this.todoCaseId = caseId;
    try {
      const ctx: common.UIAbilityContext = getContext(this) as common.UIAbilityContext;
      await agentRepo.ensureInit(ctx);
      const list: AgentTodo[] = await agentClient.fetchTodos(agentRepo.getConfig(), caseId, '', 20);
      if (meetingContext.caseId.trim() !== caseId) {
        return;
      }
      this.todos = list;
      const dl: Record<string, Object> = {};
      dl['count'] = list.length;
      this.trackFeature('todo', 'todo_loaded', 'ok', dl);
    } catch (e) {
      if (meetingContext.caseId.trim() !== caseId) {
        return;
      }
      this.todos = [];
      this.todoError = agentErrorMessage(e);
      const df: Record<string, Object> = {};
      df['reason'] = 'load_failed';
      this.trackFeature('todo', 'todo_loaded', 'failed', df);
    } finally {
      if (this.todoCaseId === caseId) {
        this.todoLoading = false;
      }
    }
  }

  /** 待办显示过滤：默认仅未完成（pending/doing/blocked），可切换查看全部 */
  private visibleTodos(): AgentTodo[] {
    if (this.todoShowAll) {
      return this.todos;
    }
    return this.todos.filter((t: AgentTodo): boolean => agentTodoIsOpen(t.status));
  }

  /** 标记待办完成：POST /agent/todos {action:'update', id, status:'done'} */
  private async markTodoDone(todo: AgentTodo): Promise<void> {
    if (this.todoUpdatingId.length > 0 || todo.status === 'done') {
      return;
    }
    const caseId: string = meetingContext.caseId;
    const caseTitle: string = meetingContext.caseTitle;
    this.todoUpdatingId = todo.id;
    const dt: Record<string, Object> = {};
    dt['todoId'] = todo.id;
    try {
      const ctx: common.UIAbilityContext = getContext(this) as common.UIAbilityContext;
      await agentRepo.ensureInit(ctx);
      const updated: AgentTodo | null = await agentClient.updateTodo(agentRepo.getConfig(), todo.id, 'done');
      const next: AgentTodo[] = [];
      for (const t of this.todos) {
        if (t.id !== todo.id) {
          next.push(t);
        } else if (updated !== null) {
          next.push(updated);
        } else {
          // 后端未回传 todo 对象时仅按已知字段本地更新状态
          next.push({
            id: t.id, caseId: t.caseId, runId: t.runId, agent: t.agent, title: t.title,
            status: 'done', priority: t.priority, createdAt: t.createdAt, updatedAt: t.updatedAt
          });
        }
      }
      this.todos = next;
      promptAction.showToast({ message: '已标记完成' });
      stepReporter.step('todo', 'todo_done', caseId, caseTitle, 'ok', dt);
    } catch (e) {
      promptAction.showToast({ message: `标记完成失败：${agentErrorMessage(e)}` });
      stepReporter.step('todo', 'todo_done', caseId, caseTitle, 'failed', dt);
    } finally {
      this.todoUpdatingId = '';
    }
  }

  /** 按 meetingContext.caseId 同步下拉序号（0 表示“不关联案件”） */
  private syncCasePick(): void {
    let pick: number = 0;
    for (let i: number = 0; i < this.caseOptions.length; i++) {
      if (this.caseOptions[i].id === meetingContext.caseId) {
        pick = i + 1;
        break;
      }
    }
    if (pick !== this.casePick) {
      this.casePick = pick;
    }
  }

  private vadSub: (p: Record<string, Object>) => void = (p): void => {
    const change = (p['possibleSpeakerChange'] as boolean) ?? false;
    this.energy = change ? 0.85 : 0.45;
  };
  private commandSub: (p: Record<string, Object>) => void = (p): void => {
    const action: string = (p['action'] as string) ?? '';
    if (action === 'start') { this.startMeeting(); }
    else if (action === 'pause') { this.pauseMeeting(); }
    else if (action === 'resume') { this.resumeMeeting(); }
    else if (action === 'stop') { this.stopMeeting(); }
    else if (action === 'scan') { this.scanScreen(); }
    else if (action === 'continuous') { this.toggleContinuous(); }
    else if (action === 'continuous_on') {
      if (!this.continuous && !this.wantContinuous) { this.toggleContinuous(); }
    } else if (action === 'continuous_off') {
      if (this.continuous || this.wantContinuous) { this.toggleContinuous(); }
    }
  };
  private searchSub: (p: Record<string, Object>) => void = (p): void => {
    this.query = (p['query'] as string) ?? '';
    this.pane = 0;
  };

  private progressSub: (p: Record<string, Object>) => void = (p): void => {
    const name: string = (p['name'] as string) ?? '';
    const phase: string = (p['phase'] as string) ?? '';
    if (phase === 'running' && name.length > 0) {
      this.agentStatus = `${name} 处理中`;
    } else if (phase === 'done' || phase === 'error') {
      this.agentStatus = '';
    }
  };
  private energySub: (p: Record<string, Object>) => void = (p): void => {
    const level: number = (p['level'] as number) ?? 0;
    this.energy = level;
  };
  private qaSub: (p: Record<string, Object>) => void = (p): void => {
    const err: string = (p['error'] as string) ?? '';
    if (err.length === 0) {
      return;
    }
    const agentId: string = (p['agentId'] as string) ?? '';
    // 视频渲染/配音是可选能力，失败不应以"语音识别异常"惊吓用户，只记录日志
    if (agentId === 'renderer' || agentId === 'narration') {
      console.warn(`[MeetingPage] optional agent warn(${agentId}): ${err}`);
      return;
    }
    this.lastError = agentId === 'perception' ? `语音识别异常：${err}` : `提示：${err}`;
  };
  /** 会中 critical 质控告警：轻量震动+Toast，10 秒冷却避免骚扰 */
  private qcSub: (p: Record<string, Object>) => void = (p): void => {
    const sev: string = (p['severity'] as string) ?? '';
    const ruleId: string = (p['ruleId'] as string) ?? '';
    if (sev !== 'critical' || ruleId.length === 0) {
      return;
    }
    if (this.state !== MeetingState.RECORDING && this.state !== MeetingState.PAUSED) {
      return;
    }
    const now: number = Date.now();
    if (now - this.lastCriticalTipAt < 10000) {
      return;
    }
    this.lastCriticalTipAt = now;
    Haptic.alert();
    const title: string = (p['title'] as string) ?? '';
    promptAction.showToast({ message: `严重质控：${ruleId} ${title}`, duration: 2500 });
  };

  /**
   * 按当前语音后端维护外部麦克风采集：
   * 云端 ASR 与端侧 CoreSpeechKit 都需要 MicCapturer 送入 PCM；
   * ASR 完全不可用时进入"仅录音"模式，把 16k PCM 同步保存为 WAV 文件。
   */
  private async ensureMicForBackend(): Promise<boolean> {
    const recordOnly: boolean = this.backend === 'unavailable' || speechAdapter.isRecordOnly();
    if (speechAdapter.needsExternalMic() || recordOnly) {
      if (micCapturer.isRunning()) {
        if (recordOnly && !micCapturer.isWavRecording()) {
          this.startRecordOnlyWav(recordOnly);
        } else if (!recordOnly && micCapturer.isWavRecording()) {
          // 后端恢复：结束仅录音 WAV（保留已录制文件）
          micCapturer.stopWavRecording();
          this.recordOnlyPath = '';
        }
        return true;
      }
      if (this.micStarting) {
        return true;
      }
      this.micStarting = true;
      try {
        let wavPath: string = '';
        if (recordOnly) {
          wavPath = FileUtil.filesPath(`meeting_audio_${Date.now()}.wav`);
          this.recordOnlyPath = wavPath;
        }
        await micCapturer.start((buf: ArrayBuffer): void => {
          const frame = agentBus.createMessage('ui', 'perception', Topics.AUDIO_FRAME, { pcm: buf });
          agentBus.dispatch(frame).catch((e: Object): void => {
            const msg: string = e instanceof Error ? e.message : JSON.stringify(e);
            // 未激活/背压拒绝属预期，避免音频帧路径刷屏
            if (msg.indexOf('AGENT_UNAVAILABLE') < 0) {
              console.error(`[Meeting] audio frame dispatch: ${msg}`);
            }
          });
        }, wavPath);
        if (recordOnly) {
          this.notifyRecordOnlyMode();
        }
        return true;
      } catch (e) {
        this.lastError = `麦克风启动失败：${JSON.stringify(e)}`;
        promptAction.showToast({ message: '麦克风启动失败，详见下方错误' });
        this.recordOnlyPath = '';
        return false;
      } finally {
        this.micStarting = false;
      }
    }
    if (micCapturer.isRunning()) {
      try {
        await micCapturer.stop();
      } catch (e) {
        console.error(`[Meeting] mic stop: ${JSON.stringify(e)}`);
      }
    }
    return true;
  }

  /** 麦克风已在运行时切换到仅录音：中途挂载 WAV 写入 */
  private startRecordOnlyWav(recordOnly: boolean): void {
    if (!recordOnly || this.recordOnlyPath.length > 0) {
      return;
    }
    const wavPath: string = FileUtil.filesPath(`meeting_audio_${Date.now()}.wav`);
    if (micCapturer.startWavRecording(wavPath)) {
      this.recordOnlyPath = wavPath;
      this.notifyRecordOnlyMode();
    }
  }

  private notifyRecordOnlyMode(): void {
    console.warn(`[Meeting] ASR 不可用，进入仅录音模式 WAV=${this.recordOnlyPath}`);
    promptAction.showToast({ message: '语音识别不可用，已切换为仅录音（16k WAV）', duration: 2500 });
    eventBus.emit(Topics.CONTEXT_CHANGED, {
      asrBackend: 'unavailable', recordOnly: true,
      notice: '仅录音模式：会议音频将保存为 16k WAV'
    });
  }

  aboutToAppear(): void {
    eventBus.on(Topics.ASR_PARTIAL, this.partialSub);
    eventBus.on(Topics.ASR_FINAL, this.finalSub);
    eventBus.on(Topics.CHUNK_READY, this.chunkSub);
    eventBus.on(Topics.GRAPH_DELTA, this.graphSub);
    eventBus.on(Topics.SUMMARY_READY, this.summarySub);
    eventBus.on(Topics.MINUTES_READY, this.minutesSub);
    eventBus.on(Topics.MINUTES_UPDATED, this.minutesSub);
    eventBus.on(Topics.CONTEXT_CHANGED, this.contextSub);
    eventBus.on(Topics.CASE_CHANGED, this.caseChangedSub);
    eventBus.on(Topics.VAD_SEGMENT, this.vadSub);
    eventBus.on(Topics.AUDIO_LEVEL, this.energySub);
    eventBus.on(Topics.QA_ALERT, this.qaSub);
    eventBus.on(Topics.QC_ALERT, this.qcSub);
    eventBus.on(Topics.AGENT_PROGRESS, this.progressSub);
    eventBus.on(Topics.TRANSCRIPT_SEARCH, this.searchSub);
    eventBus.on(Topics.UI_COMMAND, this.commandSub);
    this.utterances = meetingContext.utterances.slice();
    this.graphNodes = meetingContext.graphNodes.slice();
    this.applySummaries(meetingContext.summaries.slice());
    this.minutes = meetingContext.minutes;
    this.nearby = DistributedDevices.list();
    this.template = getMeetingTemplate();
    this.currentCaseLabel = meetingContext.caseTitle;
    // 冷启动恢复快照后同步会议标题/时长/已交付状态，避免界面显示 0:00 与通用标题
    const restored = meetingContext.meeting;
    if (restored !== null) {
      this.title = restored.title.length > 0 ? restored.title : '新的会议';
      this.elapsedMs = restored.durationMs > 0 ? restored.durationMs : 0;
      if (restored.state === MeetingState.DELIVERED) {
        this.state = MeetingState.DELIVERED;
      }
    }
    this.timer = setInterval((): void => {
      this.dots = (this.dots + 1) % 3;
      if (this.state === MeetingState.RECORDING) {
        this.elapsedMs += 1000;
      }
    }, 1000);
    setTimeout((): void => { this.appeared = true; }, 40);
    this.loadMeetingCases();
    void this.loadTodos();
  }

  aboutToDisappear(): void {
    eventBus.off(Topics.ASR_PARTIAL, this.partialSub);
    eventBus.off(Topics.ASR_FINAL, this.finalSub);
    eventBus.off(Topics.CHUNK_READY, this.chunkSub);
    eventBus.off(Topics.GRAPH_DELTA, this.graphSub);
    eventBus.off(Topics.SUMMARY_READY, this.summarySub);
    eventBus.off(Topics.MINUTES_READY, this.minutesSub);
    eventBus.off(Topics.MINUTES_UPDATED, this.minutesSub);
    eventBus.off(Topics.CONTEXT_CHANGED, this.contextSub);
    eventBus.off(Topics.CASE_CHANGED, this.caseChangedSub);
    eventBus.off(Topics.VAD_SEGMENT, this.vadSub);
    eventBus.off(Topics.AUDIO_LEVEL, this.energySub);
    eventBus.off(Topics.QA_ALERT, this.qaSub);
    eventBus.off(Topics.QC_ALERT, this.qcSub);
    eventBus.off(Topics.AGENT_PROGRESS, this.progressSub);
    eventBus.off(Topics.TRANSCRIPT_SEARCH, this.searchSub);
    eventBus.off(Topics.UI_COMMAND, this.commandSub);
    if (this.timer >= 0) {
      clearInterval(this.timer);
      this.timer = -1;
    }
    continuousVision.stop();
  }

  /** 步骤上报（带当前会议/案件关联，静默不阻塞） */
  private track(step: string, status: string, detail?: Record<string, Object>): void {
    this.trackFeature('meeting', step, status, detail);
  }

  /** 指定 feature 的步骤上报（如 voice） */
  private trackFeature(feature: string, step: string, status: string, detail?: Record<string, Object>): void {
    try {
      const mid: string = meetingContext.meeting !== null ? meetingContext.meeting.id : '';
      const refs: Record<string, string> = {};
      if (mid.length > 0) {
        refs['meetingId'] = mid;
      }
      stepReporter.step(feature, step, meetingContext.caseId, meetingContext.caseTitle, status, detail, refs);
    } catch (e) {
      // 忽略
    }
  }

  private trackVoice(step: string, status: string, detail?: Record<string, Object>): void {
    this.trackFeature('voice', step, status, detail);
  }

  private refresh(): void {
    this.utterances = meetingContext.utterances.slice();
    this.applySummaries(meetingContext.summaries.slice());
    this.graphNodes = meetingContext.graphNodes.slice();
    this.updateSuggestions();
  }

  private async scanScreen(): Promise<void> {
    if (this.scanning) {
      return;
    }
    this.scanning = true;
    this.track('scan_screen', 'started');
    try {
      if (this.continuous || this.wantContinuous) {
        await continuousVision.stop();
        this.continuous = false;
        this.wantContinuous = false;
      }
      const ctx: common.UIAbilityContext = getContext(this) as common.UIAbilityContext;
      const r: ScreenCaptureResult = await ScreenVision.capture(ctx);
      const text: string = r.text.trim();
      this.lastScanPath = r.uri;
      meetingContext.addImage(r.uri, text.length > 0 ? '大屏/白板截图' : '现场照片');
      if (text.length > 0) {
        this.applyScreenText(text);
        promptAction.showToast({ message: `已识别并保存：${this.fileName(r.uri)}` });
      } else {
        promptAction.showToast({ message: `已保存照片，未识别到文字：${this.fileName(r.uri)}` });
      }
      const d: Record<string, Object> = {};
      d['hasText'] = text.length > 0;
      d['file'] = this.fileName(r.uri);
      this.track('scan_screen', 'finished', d);
    } catch (e) {
      const err: BusinessError = e as BusinessError;
      const msg: string = err.message !== undefined && err.message.length > 0
        ? `${err.code ?? ''} ${err.message}` : `${e}`;
      console.error(`[Vision] scan failed: ${msg}`);
      this.lastError = `扫描大屏失败：${msg}`;
      promptAction.showToast({ message: '扫描失败，详见下方错误' });
      this.track('scan_screen', 'failed');
    } finally {
      this.scanning = false;
    }
  }

  private fileName(path: string): string {
    const i: number = path.lastIndexOf('/');
    return i >= 0 ? path.substring(i + 1) : path;
  }

  private applyScreenText(text: string): void {
    this.screenText = text.length > 60 ? text.substring(0, 60) + '…' : text;
    this.sceneFull = text;
    const chunkId: string = `screen_${Date.now()}`;
    agentBus.dispatch(agentBus.createMessage('ui', 'vision', Topics.SCREEN_TEXT, {
      chunkId: chunkId, text: text
    })).catch((e: Object): void => {
      console.error(`[Meeting] screen dispatch: ${this.errText(e)}`);
    });
  }

  private async switchLens(): Promise<void> {
    if (!this.continuous) {
      return;
    }
    const ok: boolean = await continuousVision.switchCamera();
    this.continuous = ok;
    this.screenText = '';
    this.lensLabel = ok ? continuousVision.cameraLabel() : '';
    if (ok) { Haptic.tap(); }
    promptAction.showToast({ message: ok ? `已切换：${this.lensLabel}` : '镜头切换失败' });
    const dl: Record<string, Object> = {};
    dl['lens'] = this.lensLabel;
    this.track('switch_lens', ok ? 'ok' : 'failed', dl);
  }

  private async toggleContinuous(): Promise<void> {
    if (this.continuous || this.wantContinuous) {
      await continuousVision.stop();
      this.continuous = false;
      this.wantContinuous = false;
      this.lensLabel = '';
      promptAction.showToast({ message: '已停止看屏' });
      this.track('continuous_vision', 'stopped');
      return;
    }
    this.track('continuous_vision', 'started');
    this.visionStarting = true;
    try {
      const ctx: common.UIAbilityContext = getContext(this) as common.UIAbilityContext;
      const granted: boolean = await continuousVision.requestPermission(ctx);
      if (!granted) {
        this.lastError = '相机权限未授权：请到 设置 → 应用 → 闻简 → 权限 开启';
        promptAction.showToast({ message: '相机权限未授权，请在系统设置中开启' });
        return;
      }
      this.previewRatio = await continuousVision.preferredRatio(ctx);
      this.wantContinuous = true;
      if (this.previewSurface.length > 0) {
        this.startContinuous();
      }
    } finally {
      this.visionStarting = false;
    }
  }

  private async startContinuous(): Promise<void> {
    if (this.visionStarting || this.continuous || this.previewSurface.length === 0) {
      return;
    }
    this.visionStarting = true;
    continuousVision.setPreviewSurface(this.previewSurface);
    try {
      const ctx: common.UIAbilityContext = getContext(this) as common.UIAbilityContext;
      const res: VisionStartResult = await continuousVision.start(ctx, (text: string): void => {
        this.applyScreenText(text);
      });
      this.continuous = res.ok;
      this.lensLabel = res.ok ? continuousVision.cameraLabel() : '';
      if (res.ok) {
        Haptic.tap();
        promptAction.showToast({ message: `连续看屏已开启 · ${this.lensLabel}` });
        const d: Record<string, Object> = {};
        d['lens'] = this.lensLabel;
        this.track('continuous_vision', 'on', d);
      } else {
        this.track('continuous_vision', 'failed');
        this.wantContinuous = false;
        if (res.reason === 'permission') {
          this.lastError = '相机权限被拒绝：请到系统设置手动开启';
        promptAction.showToast({ message: '相机权限被拒绝，请在系统设置中开启后重试' });
        } else if (res.reason === 'no_camera') {
          this.lastError = '未检测到可用摄像头（设备未向应用暴露相机）';
          promptAction.showToast({ message: '未检测到可用摄像头' });
        } else if (res.reason === 'no_profile') {
          this.lastError = '摄像头不支持拍照模式（photoProfiles=0）';
          promptAction.showToast({ message: '摄像头不支持拍照模式' });
        } else {
          this.lastError = `相机启动失败：${res.detail}`;
          promptAction.showToast({ message: `相机启动失败：${res.detail}`.substring(0, 90) });
        }
      }
    } catch (e) {
      console.error(`[Vision] continuous failed: ${JSON.stringify(e)}`);
      this.continuous = false;
      this.wantContinuous = false;
    } finally {
      this.visionStarting = false;
    }
  }

  private sceneParts(): string[] {
    const idx: number = this.sceneFull.indexOf('[场景]');
    if (idx < 0) {
      return [];
    }
    const raw: string = this.sceneFull.substring(idx + 4).trim();
    const parts: string[] = raw.split(/[；;]/);
    const out: string[] = [];
    for (const p of parts) {
      const t: string = p.trim();
      if (t.length > 0) {
        out.push(t);
      }
    }
    return out.slice(0, 4);
  }

  private hasAny(text: string, keys: string[]): boolean {
    for (const k of keys) {
      if (text.indexOf(k) >= 0) {
        return true;
      }
    }
    return false;
  }

  private updateSuggestions(): void {
    const parts: string[] = [];
    for (const s of this.summaries) {
      parts.push(s.topic);
      for (const k of s.keyPoints) {
        parts.push(k);
      }
    }
    const tail: number = Math.max(0, this.utterances.length - 6);
    for (let i: number = tail; i < this.utterances.length; i++) {
      parts.push(this.utterances[i].displayText);
    }
    const text: string = parts.join(' ');
    const out: string[] = [];
    if (this.hasAny(text, ['预算', '成本', '费用', '报价', '金额'])) { out.push('预算 / 报价表'); }
    if (this.hasAny(text, ['方案', '计划', '路线', '策略'])) { out.push('方案文档'); }
    if (this.hasAny(text, ['合同', '协议', '条款', '签署'])) { out.push('合同 / 协议'); }
    if (this.hasAny(text, ['数据', '报表', '指标', '图表', '增长'])) { out.push('数据报表'); }
    if (this.hasAny(text, ['设计', '原型', '界面', '交互'])) { out.push('设计稿 / 原型'); }
    if (this.hasAny(text, ['需求', 'PRD', '功能'])) { out.push('需求文档'); }
    this.suggestions = out.slice(0, 3);
  }

  private mainHeight(): number {
    const h: number = this.winH - 347;
    return h < 320 ? 320 : h;
  }

  private isWide(): boolean {
    return this.bp === 'md' || this.bp === 'lg';
  }

  /** 案件下拉回调：写入 meetingContext 并广播案件切换事件 */
  private pickCaseById(id: string): void {
    if (id.length === 0) {
      this.casePick = 0;
      meetingContext.caseId = '';
      meetingContext.caseTitle = '';
      this.currentCaseLabel = '';
    } else {
      let pick: number = 0;
      let title: string = '';
      for (let i: number = 0; i < this.caseOptions.length; i++) {
        if (this.caseOptions[i].id === id) {
          pick = i + 1;
          title = this.caseOptions[i].title;
          break;
        }
      }
      this.casePick = pick;
      meetingContext.caseId = id;
      meetingContext.caseTitle = title;
      this.currentCaseLabel = title;
    }
    eventBus.emit(Topics.CASE_CHANGED, {
      caseId: meetingContext.caseId,
      caseTitle: meetingContext.caseTitle
    });
  }

  private async loadMeetingCases(): Promise<void> {
    try {
      const ctx: common.UIAbilityContext = getContext(this) as common.UIAbilityContext;
      await agentRepo.ensureInit(ctx);
      if (!agentRepo.isConfigured()) {
        return;
      }
      // 启动初期网络可能尚未就绪：最多重试 3 次
      let loaded = false;
      let lastErr: string = '';
      for (let attempt = 0; attempt < 3 && !loaded; attempt++) {
        try {
          this.caseOptions = await agentClient.fetchCases(agentRepo.getConfig());
          loaded = true;
        } catch (e) {
          lastErr = JSON.stringify(e);
          await new Promise<void>((resolve: () => void): void => { setTimeout(resolve, 1200); });
        }
      }
      if (!loaded) {
        console.error(`[Meeting] load cases: ${lastErr}`);
        return;
      }
      // 恢复已关联案件的下拉状态
      for (let i = 0; i < this.caseOptions.length; i++) {
        if (this.caseOptions[i].id === meetingContext.caseId) {
          this.casePick = i + 1;
          break;
        }
      }
    } catch (e) {
      console.error(`[Meeting] load cases: ${JSON.stringify(e)}`);
    }
  }

  private chooseTemplate(id: string): void {
    this.template = id;
    setMeetingTemplate(id);
  }

  /** 修改会议主题：同步写入黑板、历史索引与加密快照（历史回看/导出文件名随之更新） */
  private async persistTitle(): Promise<void> {
    const t: string = this.title.trim().length > 0 ? this.title.trim() : '新的会议';
    if (this.title !== t) {
      this.title = t;
    }
    const m = meetingContext.meeting;
    if (m === null || m.title === t) {
      return;
    }
    m.title = t;
    try {
      const dur: number = m.durationMs > 0 ? m.durationMs
        : (m.state === MeetingState.RECORDING ? Math.max(0, Date.now() - m.createdAt) : 0);
      await meetingRepo.upsertMeeting({ id: m.id, title: t, createdAt: m.createdAt, durationMs: dur });
      await meetingRepo.saveSnapshot(m.id, meetingContext.snapshot());
      if (this.showHistory) {
        await this.loadHistory();
      }
      promptAction.showToast({ message: '会议主题已保存' });
      const d: Record<string, Object> = {};
      d['length'] = t.length;
      this.track('title_changed', 'ok', d);
    } catch (e) {
      console.error(`[Meeting] persist title: ${JSON.stringify(e)}`);
      promptAction.showToast({ message: '会议主题保存失败，请重试' });
    }
  }

  private async toggleHistory(): Promise<void> {
    if (!this.showHistory) {
      await this.loadHistory();
    }
    this.showHistory = !this.showHistory;
    this.track('history', this.showHistory ? 'opened' : 'closed');
  }

  /** 读取本地历史会议并按关联案件分组；快照里带 caseTitle/caseId，旧快照归入未关联案件 */
  private async loadHistory(): Promise<void> {
    this.historyLoading = true;
    try {
      const metas: MeetingMeta[] = await meetingRepo.listMeetings();
      const records: MeetingHistoryRecord[] = [];
      for (const meta of metas) {
        let caseId: string = '';
        let caseTitle: string = '';
        try {
          const snap: string = await meetingRepo.loadSnapshot(meta.id);
          if (snap.length > 0) {
            const obj: Record<string, Object> = JSON.parse(snap) as Record<string, Object>;
            caseId = (obj['caseId'] as string) ?? '';
            caseTitle = (obj['caseTitle'] as string) ?? '';
            if (caseTitle.length === 0) {
              const meeting = obj['meeting'] as Record<string, Object> | null;
              if (meeting !== null && meeting !== undefined) {
                caseTitle = (meeting['caseTitle'] as string) ?? '';
              }
            }
          }
        } catch (e) {
          console.error(`[Meeting] history snapshot parse: ${JSON.stringify(e)}`);
        }
        records.push({
          id: meta.id, title: meta.title, createdAt: meta.createdAt,
          durationMs: meta.durationMs, caseId: caseId, caseTitle: caseTitle
        });
      }
      const groups: MeetingHistoryGroup[] = [];
      const keyIndex: Map<string, number> = new Map<string, number>();
      for (const r of records) {
        const key: string = r.caseTitle.trim().length > 0 ? r.caseTitle.trim() : '未关联案件';
        const at: number | undefined = keyIndex.get(key);
        if (at === undefined) {
          keyIndex.set(key, groups.length);
          groups.push({ title: key, items: [r] });
        } else {
          groups[at].items.push(r);
        }
      }
      this.historyGroups = groups;
    } catch (e) {
      console.error(`[Meeting] load history: ${JSON.stringify(e)}`);
      promptAction.showToast({ message: `加载历史会议失败：${this.errText(e)}` });
    } finally {
      this.historyLoading = false;
    }
  }

  private errText(e: Object): string {
    if (e instanceof Error) {
      return (e as Error).message;
    }
    try {
      return JSON.stringify(e);
    } catch (err) {
      return `${e}`;
    }
  }

  private historyTime(ms: number): string {
    const d: Date = new Date(ms);
    const p2 = (n: number): string => n < 10 ? `0${n}` : `${n}`;
    return `${d.getFullYear()}-${p2(d.getMonth() + 1)}-${p2(d.getDate())} ${p2(d.getHours())}:${p2(d.getMinutes())}`;
  }

  /** 点击历史会议：恢复快照并刷新当前页面全部视图 */
  private async openHistoryRecord(rec: MeetingHistoryRecord): Promise<void> {
    if (this.state === MeetingState.RECORDING || this.state === MeetingState.PAUSED ||
      this.state === MeetingState.FINALIZING) {
      promptAction.showToast({ message: '会议进行中，请先结束会议再回看历史' });
      return;
    }
    try {
      const snap: string = await meetingRepo.loadSnapshot(rec.id);
      if (snap.length === 0) {
        promptAction.showToast({ message: '该会议没有可用存档' });
        return;
      }
      meetingContext.restore(snap);
      await meetingRepo.setActiveId(rec.id);
      const rawTpl: string = meetingContext.meetingTemplate;
      this.template = getMeetingTemplate();
      qcEngine.setTemplate(rawTpl);
      qcEngine.restoreFromContext();
      this.utterances = meetingContext.utterances.slice();
      this.graphNodes = meetingContext.graphNodes.slice();
      this.applySummaries(meetingContext.summaries.slice());
      this.minutes = meetingContext.minutes;
      this.partial = '';
      this.state = MeetingState.DELIVERED;
      this.title = (meetingContext.meeting !== null && meetingContext.meeting.title.length > 0)
        ? meetingContext.meeting.title : '新的会议';
      this.elapsedMs = meetingContext.meeting !== null ? meetingContext.meeting.durationMs : 0;
      this.template = getMeetingTemplate();
      this.currentCaseLabel = meetingContext.caseTitle;
      this.casePick = 0;
      for (let i = 0; i < this.caseOptions.length; i++) {
        if (this.caseOptions[i].id === meetingContext.caseId) {
          this.casePick = i + 1;
          break;
        }
      }
      this.updateSuggestions();
      eventBus.emit(Topics.CONTEXT_CHANGED, { transcriptUpdated: true, restored: rec.id });
      eventBus.emit(Topics.CASE_CHANGED, {
        caseId: meetingContext.caseId,
        caseTitle: meetingContext.caseTitle
      });
      promptAction.showToast({ message: `已回看：${rec.title}` });
      const rh: Record<string, string> = {};
      rh['meetingId'] = rec.id;
      stepReporter.step('meeting', 'history_opened', rec.caseId, rec.caseTitle, 'ok', undefined, rh);
    } catch (e) {
      console.error(`[Meeting] open history: ${JSON.stringify(e)}`);
      promptAction.showToast({ message: `打开历史会议失败：${this.errText(e)}` });
      const rh: Record<string, string> = {};
      rh['meetingId'] = rec.id;
      stepReporter.step('meeting', 'history_opened', rec.caseId, rec.caseTitle, 'failed', undefined, rh);
    }
  }

  private async startMeeting(): Promise<void> {
    Haptic.tap();
    const ctx: common.UIAbilityContext = getContext(this) as common.UIAbilityContext;
    const micOk: boolean = await PermissionService.microphone(ctx);
    if (!micOk) {
      this.lastError = '麦克风权限未授权：请到 设置 → 应用 → 闻简 → 权限 开启';
      promptAction.showToast({ message: '麦克风未授权，无法开始会议' });
      return;
    }
    this.lastError = '';
    setMeetingTemplate(this.template);
    // 新会议先清空页面上的字幕/摘要/思维图/纪要/计时，避免残留上一场内容
    this.elapsedMs = 0;
    this.partial = '';
    this.utterances = [];
    this.applySummaries([]);
    this.graphNodes = [];
    this.minutes = null;
    // 申请长时任务，避免息屏/切后台时系统冻结录音
    try {
      await backgroundTaskGuard.start(ctx);
    } catch (e) {
      console.error(`[Meeting] background task: ${JSON.stringify(e)}`);
    }
    // 会议前确保已从犀照同步 API（DeepSeek/豆包），手机直连官方服务进行识别
    try {
      await agentRepo.ensureInit(ctx);
      await apiConfigSync.syncFromXizhao();
    } catch (e) {
      console.error(`[Meeting] api sync: ${JSON.stringify(e)}`);
    }
    const pickedCase: AgentCase | null =
      this.casePick > 0 && this.casePick <= this.caseOptions.length
        ? this.caseOptions[this.casePick - 1] : null;
    const m = agentBus.createMessage('ui', 'orchestrator', Topics.MEETING_START, {
      title: this.title, domain: 'general', meetingTemplate: this.template,
      caseId: pickedCase !== null ? pickedCase.id : '',
      caseTitle: pickedCase !== null ? pickedCase.title : ''
    });
    try {
      await agentBus.dispatch(m);
    } catch (e) {
      this.lastError = `启动会议失败：${this.errText(e)}`;
      promptAction.showToast({ message: '启动会议失败，详见下方错误' });
      try { await backgroundTaskGuard.stop(); } catch (e2) {}
      return;
    }
    // 新会议按当前模板过滤并重置质控会话状态
    qcEngine.setTemplate(this.template);
    qcEngine.reset();
    this.lastCriticalTipAt = 0;
    this.offlineMode = false;
    this.refresh();
    this.state = MeetingState.RECORDING;
    presenceReporter.setCase(pickedCase !== null ? pickedCase.id : '',
      pickedCase !== null ? pickedCase.title : '');
    presenceReporter.setActivity('meeting_recording');
    const ds: Record<string, Object> = {};
    ds['template'] = this.template;
    stepReporter.step('meeting', 'started', pickedCase !== null ? pickedCase.id : '',
      pickedCase !== null ? pickedCase.title : '', 'ok', ds,
      meetingContext.meeting !== null && meetingContext.meeting.id.length > 0
        ? refs1('meetingId', meetingContext.meeting.id) : undefined);
    const micStarted: boolean = await this.ensureMicForBackend();
    if (micStarted) {
      const dvs: Record<string, Object> = {};
      dvs['backend'] = this.backend;
      this.trackVoice('started', 'ok', dvs);
    }
    if (!micStarted) {
      this.track('started', 'failed');
      this.state = MeetingState.IDLE;
      presenceReporter.setActivity('idle');
      // 回滚已启动的识别引擎与长时任务，避免残留
      try { await speechAdapter.stop(); } catch (e2) {}
      try { await backgroundTaskGuard.stop(); } catch (e3) {}
      try {
        const stopMsg = agentBus.createMessage('ui', 'orchestrator', Topics.MEETING_STOP, {});
        await agentBus.dispatch(stopMsg);
      } catch (e4) {}
    }
  }

  private async pauseMeeting(): Promise<void> {
    Haptic.tap();
    const m = agentBus.createMessage('ui', 'orchestrator', Topics.MEETING_PAUSE, {});
    try {
      await agentBus.dispatch(m);
    } catch (e) {
      this.lastError = `暂停失败：${this.errText(e)}`;
      this.track('paused', 'failed');
      return;
    }
    this.state = MeetingState.PAUSED;
    presenceReporter.setActivity('meeting_paused');
    this.track('paused', 'ok');
  }

  private async resumeMeeting(): Promise<void> {
    Haptic.tap();
    const m = agentBus.createMessage('ui', 'orchestrator', Topics.MEETING_RESUME, {});
    try {
      await agentBus.dispatch(m);
    } catch (e) {
      this.lastError = `继续失败：${this.errText(e)}`;
      this.track('resumed', 'failed');
      return;
    }
    this.state = MeetingState.RECORDING;
    presenceReporter.setActivity('meeting_recording');
    this.track('resumed', 'ok');
  }

  private async stopMeeting(): Promise<void> {
    if (this.state === MeetingState.DELIVERED) {
      return;
    }
    Haptic.tap();
    promptAction.showToast({ message: '正在生成会议总结与纪要文档…' });
    // 结束时先停掉连续看屏，避免摄像头和 OCR 定时器继续运行
    if (this.continuous || this.wantContinuous) {
      try { await continuousVision.stop(); } catch (e) {}
      this.continuous = false;
      this.wantContinuous = false;
      this.lensLabel = '';
    }
    const recordOnlyPath: string = this.recordOnlyPath;
    try {
      await micCapturer.stop();
    } catch (e) {
      console.error(`[Meeting] mic stop: ${JSON.stringify(e)}`);
    }
    if (recordOnlyPath.length > 0) {
      console.info(`[Meeting] 仅录音 16k WAV 已保存：${recordOnlyPath}`);
      this.recordOnlyPath = '';
    }
    try {
      await speechAdapter.stop();
    } catch (e) {
      console.error(`[Meeting] speech stop: ${JSON.stringify(e)}`);
    }
    const dvstop: Record<string, Object> = {};
    dvstop['utterances'] = meetingContext.utterances.length;
    this.trackVoice('stopped', 'ok', dvstop);
    try {
      await backgroundTaskGuard.stop();
    } catch (e) {
      console.error(`[Meeting] stop background task: ${JSON.stringify(e)}`);
    }
    try {
      const stop = agentBus.createMessage('ui', 'orchestrator', Topics.MEETING_STOP, {});
      await agentBus.dispatch(stop);
    } catch (e) {
      console.error(`[Meeting] stop dispatch: ${this.errText(e)}`);
      this.lastError = `结束会议处理异常：${this.errText(e)}`;
    }
    try {
      const fin = agentBus.createMessage('ui', 'orchestrator', Topics.MINUTES_FINALIZE, {});
      await agentBus.dispatch(fin);
    } catch (e) {
      console.error(`[Meeting] finalize dispatch: ${this.errText(e)}`);
      this.lastError = `生成纪要异常：${this.errText(e)}`;
    }
    this.state = MeetingState.DELIVERED;
    presenceReporter.setActivity('idle');
    const dstop: Record<string, Object> = {};
    dstop['utterances'] = this.utterances.length;
    dstop['summaries'] = this.summaries.length;
    dstop['hasMinutes'] = this.minutes !== null;
    this.track('finished', 'ok', dstop);
    eventBus.emit(Topics.NAV_MINUTES, { from: 'meeting' });
  }

  private timerText(): string {
    const m: number = Math.floor(this.elapsedMs / 60000);
    const s: number = Math.floor((this.elapsedMs % 60000) / 1000);
    return `${m}:${s.toString().padStart(2, '0')}`;
  }

  private backendLabel(): string {
    if (this.backend === 'deepseek') {
      return 'DeepSeek';
    }
    if (this.backend === 'doubao') {
      return '豆包流式';
    }
    if (this.backend === 'core_speech_kit' || this.backend === 'sherpa_onnx') {
      return '端侧离线';
    }
    if (this.backend === 'unavailable') {
      return '不可用';
    }
    return '启动时自动选择';
  }

  build() {
    Column({ space: 10 }) {
      this.Header()

      Scroll() {
        Column({ space: 12 }) {
      if (this.nearby.length > 0) {
        Row({ space: 6 }) {
          Circle().width(6).height(6).fill(Theme.SUCCESS)
          Text(`附近 ${this.nearby.length} 台设备 · 手机可当镜头`)
            .fontSize(10)
            .fontColor(Theme.TEXT_SECONDARY)
          Blank()
          Text('怎么用')
            .fontSize(10)
            .fontColor(Theme.QUANTUM_BLUE)
            .onClick((): void => {
              promptAction.showToast({ message: '在系统超级终端连接手机后，扫描大屏/连续看屏会由系统相机路由' });
            })
        }
        .width('100%')
        .padding({ left: 10, right: 10, top: 6, bottom: 6 })
        .backgroundColor(Theme.GLASS_CARD)
        .borderRadius(12)
        .border({ width: 1, color: Theme.GLASS_BORDER })
      }
      this.Hero()
      this.TemplateBar()
      this.HistoryButtons()
      if (this.showHistory) {
        this.HistorySection()
      }
      this.Controls()
      QcAlertPanel()
      if (this.caseOptions.length > 0) {
        CasePicker({
          title: '关联案件',
          caseId: this.casePick > 0 && this.casePick <= this.caseOptions.length
            ? this.caseOptions[this.casePick - 1].id : '',
          caseLabel: this.currentCaseLabel,
          cases: this.caseOptions,
          casesNote: '',
          casesLoading: false,
          allowEmpty: true,
          onRefresh: (): void => { void this.loadMeetingCases(); },
          onPick: (id: string): void => { this.pickCaseById(id); }
        })
      }
      this.TodoCard()
      if (this.showVideoImport) {
        VideoImportPanel({
          onRunningChange: (running: boolean): void => {
            this.state = running ? MeetingState.RECORDING : MeetingState.DELIVERED;
          }
        })
      }
      if (this.showMultiImport) {
        MultiSourcePanel()
      }
      if (this.lastError.length > 0) {
        Row({ space: 8 }) {
          Text(this.lastError)
            .fontSize(10)
            .fontColor(Theme.ERROR)
            .lineHeight(15)
            .maxLines(4)
            .layoutWeight(1)
          Text('复制')
            .fontSize(10)
            .fontColor(Theme.QUANTUM_BLUE)
            .onClick((): void => { Clipboard.copy(this.lastError); })
        }
        .width('100%')
        .padding(8)
        .backgroundColor('rgba(239,68,68,0.08)')
        .borderRadius(9)
      }
      if (this.lastScanPath.length > 0) {
        Row({ space: 8 }) {
          Text(`最近扫描：${this.fileName(this.lastScanPath)}`)
            .fontSize(10)
            .fontColor(Theme.TEXT_SECONDARY)
            .layoutWeight(1)
            .maxLines(1)
            .textOverflow({ overflow: TextOverflow.Ellipsis })
          Text('复制路径')
            .fontSize(10)
            .fontColor(Theme.QUANTUM_BLUE)
            .onClick((): void => { Clipboard.copy(this.lastScanPath); })
        }
        .width('100%')
        .padding({ left: 10, right: 10, top: 7, bottom: 7 })
        .backgroundColor(Theme.GLASS_CARD)
        .borderRadius(10)
        .border({ width: 1, color: Theme.GLASS_BORDER })
      }

      if (this.suggestions.length > 0 && this.pane !== 0) {
        Row({ space: 8 }) {
          Text('建议补充')
            .fontSize(11)
            .fontColor(Theme.TEXT_SECONDARY)
          ForEach(this.suggestions, (item: string, idx: number) => {
            Text(item)
              .fontSize(11)
              .fontColor(Theme.ACCENT_PURPLE)
              .padding({ left: 9, right: 9, top: 5, bottom: 5 })
              .backgroundColor(Theme.HALO_PURPLE)
              .borderRadius(10)
          }, (item: string, idx: number) => `${idx}_${item}`)
          Blank()
          Text('去上传')
            .fontSize(11)
            .fontColor(Theme.QUANTUM_BLUE)
            .onClick((): void => { this.showUpload = true; })
        }
        .width('100%')
        .padding({ left: 12, right: 12, top: 9, bottom: 9 })
        .backgroundColor(Theme.GLASS_CARD)
        .borderRadius(14)
        .border({ width: 1, color: Theme.GLASS_BORDER })
      }

      if (this.showUpload) {
        UploadPanel()
      }
      if (this.isWide()) {
        if (this.wantContinuous) {
          Row({ space: 10 }) {
            Column() { this.TranscriptBody() }.layoutWeight(1).height('100%')
            Column() { this.LiveInsightBody() }.layoutWeight(1).height('100%')
            Column() { this.CameraPanel() }.width(260).height('100%')
          }
          .height(this.mainHeight())
          .width('100%')
          .alignItems(VerticalAlign.Top)
        } else {
          Row({ space: 12 }) {
            Column() { this.TranscriptBody() }.layoutWeight(1).height('100%')
            Column() { this.InsightBody() }.width(400).height('100%')
          }
          .height(this.mainHeight())
          .width('100%')
          .alignItems(VerticalAlign.Top)
        }
      } else {
        if (this.wantContinuous) {
          Column() { this.CameraPanel() }
            .width('100%')
            .constraintSize({ maxWidth: 340 })
            .alignSelf(ItemAlign.Start)
        }
        this.Segmented()
        Column() {
          if (this.pane === 0) {
            this.TranscriptBody()
          } else {
            this.InsightBody()
          }
        }
        .height(this.mainHeight())
        .width('100%')
      }
        }
        .width('100%')
      }
      .layoutWeight(1)
      .width('100%')
      .scrollBar(BarState.Off)

      // 字幕页已把问答内嵌到同一面板，其余页保留独立入口
      if (this.pane !== 0) {
        InteractionPanel()
      }
    }
    .padding({ left: 14, right: 14, top: 10, bottom: 14 })
    .width('100%')
    .height('100%')
    .backgroundColor(Theme.BG_DEEP)
    .opacity(this.appeared ? 1 : 0)
    .translate({ y: this.appeared ? 0 : 14 })
    .animation({ duration: 420, curve: Curve.EaseOut })
    .onAreaChange((_oldValue: Area, newValue: Area): void => {
      const w: number = parseFloat(newValue.width.toString());
      if (!isNaN(w)) {
        this.bp = BreakpointUtil.of(w);
      }
      const h: number = parseFloat(newValue.height.toString());
      if (!isNaN(h)) {
        this.winH = h;
      }
    })
  }

  @Builder
  CameraPanel() {
    Column({ space: 7 }) {
      Row({ space: 6 }) {
        Circle().width(6).height(6).fill(Theme.ERROR)
        Text(this.lensLabel.length > 0 ? `实时画面 · ${this.lensLabel}` : '实时画面')
          .fontSize(11)
          .fontColor(Theme.TEXT_SECONDARY)
        Blank()
        Text('停止')
          .fontSize(10)
          .fontColor(Theme.ERROR)
          .onClick((): void => { this.toggleContinuous(); })
      }
      .width('100%')

      XComponent({ id: 'camPreview', type: XComponentType.SURFACE, controller: this.camController })
        .width('100%')
        .aspectRatio(this.previewRatio)
        .borderRadius(12)
        .onLoad((): void => {
          this.previewSurface = this.camController.getXComponentSurfaceId();
          if (this.wantContinuous) {
            this.startContinuous();
          }
        })

      if (this.screenText.length > 0) {
        Text(this.screenText)
          .fontSize(10)
          .fontColor(Theme.TEXT_SECONDARY)
          .lineHeight(15)
          .maxLines(3)
          .textOverflow({ overflow: TextOverflow.Ellipsis })
          .width('100%')
      }
    }
    .padding(10)
    .width('100%')
    .backgroundColor(Theme.GLASS_CARD)
    .borderRadius(18)
    .border({ width: 1, color: Theme.GLASS_BORDER })
    .shadow({ radius: 16, color: Theme.SHADOW, offsetY: 6 })
    .clip(true)
  }

  /** 办案待办紧凑卡片：当前案件桌面 Agent 任务清单（离线不影响主流程） */
  @Builder
  TodoCard() {
    Column({ space: 8 }) {
      Row({ space: 6 }) {
        Text('办案待办')
          .fontSize(13)
          .fontWeight(FontWeight.Medium)
          .fontColor(Theme.TEXT_PRIMARY)
        if (this.currentCaseLabel.length > 0) {
          Text(this.currentCaseLabel)
            .fontSize(10)
            .fontColor(Theme.QUANTUM_BLUE)
            .layoutWeight(1)
            .maxLines(1)
            .textOverflow({ overflow: TextOverflow.Ellipsis })
        } else {
          Blank()
        }
        Text(this.todoShowAll ? '仅看未完成' : '查看全部')
          .fontSize(10)
          .fontColor(this.todoCaseId.length > 0 ? Theme.QUANTUM_BLUE : Theme.TEXT_TERTIARY)
          .padding({ left: 8, right: 8, top: 4, bottom: 4 })
          .backgroundColor(Theme.HALO_BLUE)
          .borderRadius(9)
          .onClick((): void => { this.todoShowAll = !this.todoShowAll; })
        Text('刷新')
          .fontSize(10)
          .fontColor(this.todoCaseId.length > 0 ? Theme.QUANTUM_BLUE : Theme.TEXT_TERTIARY)
          .padding({ left: 8, right: 8, top: 4, bottom: 4 })
          .backgroundColor(Theme.GLASS_STRONG)
          .borderRadius(9)
          .onClick((): void => {
            if (this.todoCaseId.length > 0 || meetingContext.caseId.length > 0) {
              void this.loadTodos();
            }
          })
      }
      .width('100%')

      if (this.todoCaseId.length === 0 && !this.todoLoading) {
        Text('选择关联案件后显示桌面 Agent 办案待办')
          .fontSize(11)
          .fontColor(Theme.TEXT_TERTIARY)
          .width('100%')
          .lineHeight(16)
      } else if (this.todoLoading) {
        Row({ space: 8 }) {
          LoadingProgress()
            .width(16)
            .height(16)
            .color(Theme.QUANTUM_BLUE)
          Text('正在加载办案待办…')
            .fontSize(11)
            .fontColor(Theme.TEXT_SECONDARY)
            .layoutWeight(1)
        }
        .width('100%')
      } else if (this.todoError.length > 0) {
        Row({ space: 8 }) {
          Text(`待办加载失败：${this.todoError}`)
            .fontSize(11)
            .fontColor(Theme.WARNING)
            .lineHeight(16)
            .maxLines(3)
            .textOverflow({ overflow: TextOverflow.Ellipsis })
            .layoutWeight(1)
          Text('重试')
            .fontSize(11)
            .fontColor(Theme.QUANTUM_BLUE)
            .padding({ left: 8, right: 8, top: 4, bottom: 4 })
            .backgroundColor(Theme.GLASS_STRONG)
            .borderRadius(8)
            .onClick((): void => { void this.loadTodos(); })
        }
        .width('100%')
        .alignItems(VerticalAlign.Top)
      } else if (this.visibleTodos().length === 0) {
        Text(this.todoShowAll ? '当前案件暂无待办任务' : '当前案件暂无未完成待办（可切换查看全部）')
          .fontSize(11)
          .fontColor(Theme.TEXT_TERTIARY)
          .width('100%')
          .lineHeight(16)
      } else {
        ForEach(this.visibleTodos(), (t: AgentTodo) => {
          this.TodoRow(t)
        }, (t: AgentTodo): string => `${t.id}_${t.status}`)
      }
    }
    .padding(12)
    .width('100%')
    .backgroundColor(Theme.GLASS_CARD)
    .borderRadius(16)
    .border({ width: 1, color: Theme.GLASS_BORDER })
  }

  @Builder
  TodoRow(t: AgentTodo) {
    Row({ space: 8 }) {
      Circle()
        .width(7)
        .height(7)
        .fill(t.status === 'doing' ? Theme.QUANTUM_BLUE
          : (t.status === 'blocked' ? Theme.ERROR : (t.status === 'done' ? Theme.SUCCESS : Theme.WARNING)))
      Column({ space: 3 }) {
        Text(t.title.length > 0 ? t.title : '（无标题任务）')
          .fontSize(12)
          .fontColor(t.status === 'done' ? Theme.TEXT_TERTIARY : Theme.TEXT_PRIMARY)
          .lineHeight(17)
          .width('100%')
          .maxLines(2)
          .textOverflow({ overflow: TextOverflow.Ellipsis })
        Flex({ wrap: FlexWrap.Wrap }) {
          Text(agentTodoStatusLabel(t.status))
            .fontSize(9)
            .fontColor(t.status === 'blocked' ? Theme.ERROR
              : (t.status === 'done' ? Theme.SUCCESS : Theme.QUANTUM_BLUE))
            .padding({ left: 6, right: 6, top: 2, bottom: 2 })
            .backgroundColor(Theme.GLASS_STRONG)
            .borderRadius(7)
            .margin({ right: 4, bottom: 2 })
          if (agentTodoPriorityLabel(t.priority).length > 0) {
            Text(agentTodoPriorityLabel(t.priority))
              .fontSize(9)
              .fontColor(Theme.ACCENT_PURPLE)
              .padding({ left: 6, right: 6, top: 2, bottom: 2 })
              .backgroundColor(Theme.HALO_PURPLE)
              .borderRadius(7)
              .margin({ right: 4, bottom: 2 })
          }
          if (t.agent.length > 0) {
            Text(`执行：${t.agent}`)
              .fontSize(9)
              .fontColor(Theme.TEXT_TERTIARY)
              .padding({ left: 6, right: 6, top: 2, bottom: 2 })
              .backgroundColor(Theme.GLASS_STRONG)
              .borderRadius(7)
              .margin({ right: 4, bottom: 2 })
              .maxLines(1)
          }
        }
        .width('100%')
      }
      .alignItems(HorizontalAlign.Start)
      .layoutWeight(1)

      if (t.status !== 'done') {
        Text(this.todoUpdatingId === t.id ? '提交中…' : '完成')
          .fontSize(10)
          .fontColor('#FFFFFF')
          .padding({ left: 9, right: 9, top: 5, bottom: 5 })
          .backgroundColor(this.todoUpdatingId === t.id ? Theme.TEXT_TERTIARY : Theme.SUCCESS)
          .borderRadius(9)
          .onClick((): void => { void this.markTodoDone(t); })
      }
    }
    .width('100%')
    .padding({ left: 8, right: 8, top: 7, bottom: 7 })
    .backgroundColor(Theme.GLASS_STRONG)
    .borderRadius(12)
    .border({ width: 1, color: Theme.GLASS_BORDER })
    .alignItems(VerticalAlign.Top)
  }

  @Builder
  Header() {
    Row() {
      PageHeader({ title: '闻简', subtitle: '实时会议智能体 · 听尽群言，落笔成史' })
      Blank()
      Row({ space: 6 }) {
        Circle()
          .width(8)
          .height(8)
          .fill(this.state === MeetingState.RECORDING ? Theme.ERROR : Theme.TEXT_TERTIARY)
        Text(this.state === MeetingState.RECORDING ? '录制中' : `${this.state}`)
          .fontSize(11)
          .fontColor(Theme.TEXT_SECONDARY)
      }
      .padding({ left: 10, right: 10, top: 6, bottom: 6 })
      .backgroundColor(Theme.GLASS_STRONG)
      .borderRadius(14)
      .border({ width: 1, color: Theme.GLASS_BORDER })

      if (this.agentStatus.length > 0) {
        Text(this.agentStatus)
          .fontSize(10)
          .fontColor(Theme.QUANTUM_BLUE)
          .margin({ left: 6 })
          .padding({ left: 8, right: 8, top: 5, bottom: 5 })
          .backgroundColor(Theme.HALO_BLUE)
          .borderRadius(10)
      }
    }
    .width('100%')
    .margin({ top: 4 })
  }

  @Builder
  Hero() {
    Column({ space: 8 }) {
      Row({ space: 8 }) {
        Text('会议主题')
          .fontSize(10)
          .fontColor(Theme.TEXT_TERTIARY)
        TextInput({ text: this.title, placeholder: '输入会议主题，例如 案情分析会' })
          .fontSize(13)
          .fontColor(Theme.TEXT_PRIMARY)
          .height(38)
          .layoutWeight(1)
          .backgroundColor(Theme.GLASS_STRONG)
          .borderRadius(10)
          .onChange((v: string): void => { this.title = v; })
          .onSubmit((): void => { void this.persistTitle(); })
          .onBlur((): void => { void this.persistTitle(); })
      }
      .width('100%')

      Row() {
        Column({ space: 2 }) {
          Text(this.timerText())
            .fontSize(36)
            .fontWeight(FontWeight.Bold)
            .fontColor(Theme.TEXT_PRIMARY)
          Text(`实际后端：${this.backendLabel()}${this.offlineMode ? ' · 离线模式' : ''}`)
            .fontSize(11)
            .fontColor(this.offlineMode ? Theme.WARNING : Theme.TEXT_SECONDARY)
        }
        .alignItems(HorizontalAlign.Start)
        Blank()
        Stack({ alignContent: Alignment.Center }) {
          Circle()
            .width(60)
            .height(60)
            .fill(this.state === MeetingState.RECORDING ? Theme.ERROR : Theme.QUANTUM_BLUE)
            .opacity(0.14)
            .blur(14)
          Circle()
            .width(54)
            .height(54)
            .fill(this.state === MeetingState.RECORDING ? Theme.ERROR : Theme.QUANTUM_BLUE)
          Text(this.state === MeetingState.RECORDING ? 'II' : '▶')
            .fontSize(18)
            .fontColor('#FFFFFF')
            .fontWeight(FontWeight.Bold)
        }
        .onClick((): void => {
          Animations.press((): void => {
            if (this.state === MeetingState.IDLE || this.state === MeetingState.DELIVERED) {
              this.startMeeting();
            } else if (this.state === MeetingState.RECORDING) {
              this.pauseMeeting();
            } else {
              this.resumeMeeting();
            }
          });
        })
      }
      .width('100%')

      WaveParticle({ active: this.state === MeetingState.RECORDING, energy: this.energy })
        .height(56)


      if (this.scanning || this.continuous) {
        Row({ space: 8 }) {
          ForEach([0, 1, 2], (i: number) => {
            Circle()
              .width(6)
              .height(6)
              .fill(Theme.ENERGY_CYAN)
              .opacity(this.dots === i ? 1 : 0.25)
              .animation({ duration: 300, curve: Curve.EaseInOut })
          }, (i: number) => `s${i}`)
          Text(this.continuous ? '持续识别会议大屏…' : '正在识别会议大屏…')
            .fontSize(11)
            .fontColor(Theme.TEXT_SECONDARY)
        }
        .padding({ left: 10, right: 10, top: 6, bottom: 6 })
        .backgroundColor(Theme.GLASS_STRONG)
        .borderRadius(12)
      }

      if (this.screenText.length > 0) {
        Text(`大屏识别 · ${this.screenText}`)
          .fontSize(11)
          .fontColor(Theme.TEXT_SECONDARY)
          .maxLines(1)
          .textOverflow({ overflow: TextOverflow.Ellipsis })
          .padding({ left: 10, right: 10, top: 6, bottom: 6 })
          .backgroundColor(Theme.HALO_CYAN)
          .borderRadius(12)
          .width('100%')
      }

    }
    .padding(12)
    .width('100%')
    .backgroundColor(Theme.GLASS_CARD)
    .backgroundBlurStyle(BlurStyle.Thin)
    .borderRadius(24)
    .border({ width: 1, color: Theme.GLASS_HIGHLIGHT })
    .shadow({ radius: 26, color: Theme.SHADOW, offsetY: 10 })
  }

  @Builder
  TemplateBar() {
    Column({ space: 8 }) {
      Row({ space: 8 }) {
        Text('会议模板')
          .fontSize(11)
          .fontColor(Theme.TEXT_SECONDARY)
        Blank()
        if (this.currentCaseLabel.length > 0) {
          Text(`关联案件：${this.currentCaseLabel}`)
            .fontSize(10)
            .fontColor(Theme.QUANTUM_BLUE)
            .maxLines(1)
            .textOverflow({ overflow: TextOverflow.Ellipsis })
            .constraintSize({ maxWidth: 180 })
        } else {
          Text('未关联案件')
            .fontSize(10)
            .fontColor(Theme.TEXT_TERTIARY)
        }
      }
      .width('100%')

      Flex({ wrap: FlexWrap.Wrap, justifyContent: FlexAlign.Start, alignItems: ItemAlign.Center }) {
        ForEach(MEETING_TEMPLATES, (t: MeetingTemplateOption) => {
          Text(t.label)
            .fontSize(11)
            .fontWeight(this.template === t.id ? FontWeight.Medium : FontWeight.Normal)
            .fontColor(this.template === t.id ? '#FFFFFF' : Theme.TEXT_SECONDARY)
            .padding({ left: 10, right: 10, top: 6, bottom: 6 })
            .margin({ right: 6, bottom: 6 })
            .backgroundColor(this.template === t.id ? Theme.QUANTUM_BLUE : Theme.GLASS_STRONG)
            .borderRadius(12)
            .border({ width: 1, color: this.template === t.id ? Theme.QUANTUM_BLUE : Theme.GLASS_BORDER })
            .animation({ duration: 200, curve: Curve.EaseOut })
            .onClick((): void => { this.chooseTemplate(t.id); })
        }, (t: MeetingTemplateOption) => t.id)
      }
      .width('100%')
    }
    .width('100%')
    .padding({ left: 12, right: 12, top: 8, bottom: 8 })
    .backgroundColor(Theme.GLASS_CARD)
    .borderRadius(14)
    .border({ width: 1, color: Theme.GLASS_BORDER })
  }

  @Builder
  HistoryButtons() {
    Row({ space: 8 }) {
      Text(this.showHistory ? '收起历史会议' : '历史会议（按案件分组）')
        .fontSize(11)
        .fontColor(Theme.QUANTUM_BLUE)
        .padding({ left: 10, right: 10, top: 6, bottom: 6 })
        .backgroundColor(Theme.GLASS_STRONG)
        .borderRadius(10)
        .border({ width: 1, color: Theme.GLASS_BORDER })
        .onClick((): void => { this.toggleHistory(); })
      Blank()
      if (this.historyLoading) {
        Text('加载中…').fontSize(10).fontColor(Theme.TEXT_TERTIARY)
      }
    }
    .width('100%')
  }

  @Builder
  HistorySection() {
    Column({ space: 8 }) {
      if (this.historyGroups.length === 0) {
        Text('还没有历史会议存档')
          .fontSize(11)
          .fontColor(Theme.TEXT_TERTIARY)
      }
      ForEach(this.historyGroups, (g: MeetingHistoryGroup) => {
        Column({ space: 6 }) {
          Row({ space: 6 }) {
            Circle().width(6).height(6).fill(Theme.ACCENT_PURPLE)
            Text(g.title)
              .fontSize(11)
              .fontWeight(FontWeight.Medium)
              .fontColor(Theme.ACCENT_PURPLE)
              .maxLines(1)
              .textOverflow({ overflow: TextOverflow.Ellipsis })
              .layoutWeight(1)
            Text(`${g.items.length} 场`).fontSize(10).fontColor(Theme.TEXT_TERTIARY)
          }
          .width('100%')
          ForEach(g.items, (r: MeetingHistoryRecord) => {
            Row({ space: 8 }) {
              Column({ space: 2 }) {
                Text(r.title)
                  .fontSize(12)
                  .fontColor(Theme.TEXT_PRIMARY)
                  .maxLines(1)
                  .textOverflow({ overflow: TextOverflow.Ellipsis })
                Text(this.historyTime(r.createdAt))
                  .fontSize(10)
                  .fontColor(Theme.TEXT_TERTIARY)
              }
              .alignItems(HorizontalAlign.Start)
              .layoutWeight(1)
              Text('回看')
                .fontSize(10)
                .fontColor(Theme.QUANTUM_BLUE)
                .padding({ left: 8, right: 8, top: 4, bottom: 4 })
                .backgroundColor(Theme.HALO_BLUE)
                .borderRadius(8)
            }
            .width('100%')
            .padding({ left: 8, right: 8, top: 6, bottom: 6 })
            .backgroundColor(Theme.GLASS_STRONG)
            .borderRadius(10)
            .onClick((): void => { this.openHistoryRecord(r); })
          }, (r: MeetingHistoryRecord) => r.id)
        }
        .width('100%')
        .padding(8)
        .backgroundColor(Theme.GLASS_CARD)
        .borderRadius(12)
        .border({ width: 1, color: Theme.GLASS_BORDER })
      }, (g: MeetingHistoryGroup) => g.title)
    }
    .width('100%')
  }

  @Builder
  Controls() {
    Flex({ wrap: FlexWrap.Wrap, justifyContent: FlexAlign.Start, alignItems: ItemAlign.Center }) {
      if (this.state === MeetingState.IDLE || this.state === MeetingState.DELIVERED) {
        Button('开始会议')
          .type(ButtonType.Capsule)
          .margin({ right: 8, bottom: 8 })
          .fontSize(14)
          .fontColor('#FFFFFF')
          .backgroundColor(Theme.QUANTUM_BLUE)
          .shadow({ radius: 18, color: Theme.SHADOW_STRONG, offsetY: 8 })
          .onClick((): void => { this.startMeeting(); })
        Button(this.showImportMenu ? '收起导入' : '导入')
          .type(ButtonType.Capsule)
          .margin({ right: 8, bottom: 8 })
          .fontSize(13)
          .fontColor(Theme.QUANTUM_BLUE)
          .backgroundColor(Theme.GLASS_STRONG)
          .border({ width: 1, color: Theme.GLASS_BORDER })
          .onClick((): void => { this.showImportMenu = !this.showImportMenu; })
        if (this.showImportMenu) {
          Button('会议视频')
            .type(ButtonType.Capsule)
            .margin({ right: 8, bottom: 8 })
            .fontSize(12)
            .fontColor(Theme.ACCENT_PURPLE)
            .backgroundColor(Theme.GLASS_STRONG)
            .border({ width: 1, color: Theme.GLASS_BORDER })
            .onClick((): void => {
              this.showVideoImport = !this.showVideoImport;
              this.track('video_import', this.showVideoImport ? 'opened' : 'closed');
            })
          Button('多文件/图片')
            .type(ButtonType.Capsule)
            .margin({ right: 8, bottom: 8 })
            .fontSize(12)
            .fontColor(Theme.QUANTUM_BLUE)
            .backgroundColor(Theme.GLASS_STRONG)
            .border({ width: 1, color: Theme.GLASS_BORDER })
            .onClick((): void => {
              this.showMultiImport = !this.showMultiImport;
              this.track('multi_import', this.showMultiImport ? 'opened' : 'closed');
            })
        }
      } else {
        if (this.state === MeetingState.RECORDING) {
          Button('暂停')
            .type(ButtonType.Capsule)
          .margin({ right: 8, bottom: 8 })
            .fontSize(13)
            .fontColor(Theme.TEXT_PRIMARY)
            .backgroundColor(Theme.GLASS_STRONG)
            .border({ width: 1, color: Theme.GLASS_BORDER })
            .onClick((): void => { this.pauseMeeting(); })
        } else {
          Button('继续')
            .type(ButtonType.Capsule)
          .margin({ right: 8, bottom: 8 })
            .fontSize(13)
            .fontColor('#FFFFFF')
            .backgroundColor(Theme.SUCCESS)
            .onClick((): void => { this.resumeMeeting(); })
        }
        Button('一键会议总结')
          .type(ButtonType.Capsule)
          .margin({ right: 8, bottom: 8 })
          .fontSize(13)
          .fontColor('#FFFFFF')
          .backgroundColor(Theme.ERROR)
          .onClick((): void => { this.stopMeeting(); })
      }
      Button(this.scanning ? '识别中…' : '扫描大屏')
        .type(ButtonType.Capsule)
          .margin({ right: 8, bottom: 8 })
        .fontSize(12)
        .fontColor(Theme.QUANTUM_BLUE)
        .backgroundColor(Theme.GLASS_STRONG)
        .border({ width: 1, color: Theme.GLASS_BORDER })
        .onClick((): void => { this.scanScreen(); })
      Button(this.visionStarting ? '启动中…' : ((this.continuous || this.wantContinuous) ? '停止看屏' : '连续看屏'))
        .type(ButtonType.Capsule)
          .margin({ right: 8, bottom: 8 })
        .fontSize(12)
        .fontColor((this.continuous || this.wantContinuous) ? '#FFFFFF' : Theme.ACCENT_PURPLE)
        .backgroundColor((this.continuous || this.wantContinuous) ? Theme.ACCENT_PURPLE : Theme.GLASS_STRONG)
        .border({ width: 1, color: Theme.GLASS_BORDER })
        .onClick((): void => { this.toggleContinuous(); })
      if (this.continuous) {
        Text(this.lensLabel)
          .fontSize(10)
          .fontColor(Theme.TEXT_SECONDARY)
        Button('切换镜头')
          .type(ButtonType.Capsule)
          .margin({ right: 8, bottom: 8 })
          .fontSize(12)
          .fontColor(Theme.TEXT_PRIMARY)
          .backgroundColor(Theme.GLASS_STRONG)
          .border({ width: 1, color: Theme.GLASS_BORDER })
          .onClick((): void => { this.switchLens(); })
      }
      Button(this.showUpload ? '收起资料' : '上传资料')
        .type(ButtonType.Capsule)
          .margin({ right: 8, bottom: 8 })
        .fontSize(12)
        .fontColor(Theme.TEXT_PRIMARY)
        .backgroundColor(Theme.GLASS_STRONG)
        .border({ width: 1, color: Theme.GLASS_BORDER })
        .onClick((): void => {
          this.showUpload = !this.showUpload;
          this.track('upload_panel', this.showUpload ? 'opened' : 'closed');
        })
    }
    .width('100%')
  }

  @Builder
  Segmented() {
    Row({ space: 6 }) {
      this.SegItem('字幕', 0)
      this.SegItem('思维图', 1)
      this.SegItem('纪要', 2)
    }
    .width('100%')
    .padding(4)
    .backgroundColor('rgba(15,23,42,0.04)')
    .borderRadius(16)
  }

  @Builder
  SegItem(label: string, index: number) {
    Text(label)
      .fontSize(12)
      .fontWeight(this.pane === index ? FontWeight.Medium : FontWeight.Normal)
      .fontColor(this.pane === index ? Theme.QUANTUM_BLUE : Theme.TEXT_SECONDARY)
      .textAlign(TextAlign.Center)
      .layoutWeight(1)
      .padding({ top: 8, bottom: 8 })
      .backgroundColor(this.pane === index ? Theme.GLASS_STRONG : Color.Transparent)
      .borderRadius(12)
      .animation({ duration: 240, curve: Curve.EaseOut })
      .onClick((): void => {
        this.pane = index;
        const dv: Record<string, Object> = {};
        dv['view'] = label;
        this.track('view_switched', 'ok', dv);
      })
  }

  @Builder
  TranscriptBody() {
    Column({ space: 8 }) {
      Row() {
        Text('实时字幕')
          .fontSize(13)
          .fontWeight(FontWeight.Medium)
          .fontColor(Theme.TEXT_PRIMARY)
        Blank()
        if (this.query.length > 0) {
          Text(`筛选：${this.query} ×`)
            .fontSize(10)
            .fontColor(Theme.QUANTUM_BLUE)
            .padding({ left: 8, right: 8, top: 4, bottom: 4 })
            .backgroundColor(Theme.HALO_BLUE)
            .borderRadius(9)
            .margin({ right: 6 })
            .onClick((): void => { this.query = ''; })
        }
        Text(`${this.utterances.length} 段`)
          .fontSize(11)
          .fontColor(Theme.TEXT_SECONDARY)
      }
      .width('100%')

      LiveTranscript({ utterances: $utterances, query: this.query })
        .height(this.mainHeight() - 176)

      // 字幕与问犀照合并为同一面板：对话流在上，指令输入固定在底部
      InteractionPanel({ inline: true })
    }
    .padding(12)
    .width('100%')
    .height('100%')
    .backgroundColor(Theme.GLASS_CARD)
    .backgroundBlurStyle(BlurStyle.Thin)
    .borderRadius(20)
    .border({ width: 1, color: Theme.GLASS_HIGHLIGHT })
    .shadow({ radius: 20, color: Theme.SHADOW, offsetY: 8 })
  }

  @Builder
  LiveInsightBody() {
    Column({ space: 8 }) {
      Row() {
        Text('实时思维图')
          .fontSize(11)
          .fontWeight(FontWeight.Medium)
          .fontColor(Theme.TEXT_PRIMARY)
        Blank()
        Text(`${this.graphNodes.length} 节点`)
          .fontSize(9)
          .fontColor(Theme.TEXT_TERTIARY)
      }
      .width('100%')

      Column() {
        if (this.graphNodes.length === 0) {
          this.EmptyState('正在从发言中构建思维图')
        } else {
          MindMapView({ nodes: $graphNodes }).width('100%').height('100%')
        }
      }
      .layoutWeight(1)
      .width('100%')

      Divider().color(Theme.GLASS_BORDER).strokeWidth(1)

      Row() {
        Text('实时纪要')
          .fontSize(11)
          .fontWeight(FontWeight.Medium)
          .fontColor(Theme.TEXT_PRIMARY)
        Blank()
        Text(`${this.summaries.length} 段`)
          .fontSize(9)
          .fontColor(Theme.TEXT_TERTIARY)
      }
      .width('100%')

      List({ space: 8 }) {
        LazyForEach(this.summaryDS, (item: ChunkSummary) => {
          ListItem() { this.SummaryCard(item) }
        }, (item: ChunkSummary): string => item.chunkId)
        if (this.minutes !== null) {
          ListItem() { MinutesCard({ minutes: this.minutes }) }
        }
      }
      .layoutWeight(1)
      .width('100%')
    }
    .padding(12)
    .width('100%')
    .height('100%')
    .backgroundColor(Theme.GLASS_CARD)
    .borderRadius(18)
    .border({ width: 1, color: Theme.GLASS_BORDER })
  }

  @Builder
  InsightBody() {
    Column({ space: 10 }) {
      Row({ space: 6 }) {
        this.InsightTab('思维图', 0)
        this.InsightTab('实时纪要', 1)
      }
      .width('100%')
      .padding(4)
      .backgroundColor('rgba(15,23,42,0.04)')
      .borderRadius(14)

      if (this.sceneParts().length > 0) {
        Column({ space: 4 }) {
          Text('现场洞察')
            .fontSize(10)
            .fontColor(Theme.TEXT_TERTIARY)
            .width('100%')
          ForEach(this.sceneParts(), (p: string, idx: number) => {
            Text(p)
              .fontSize(11)
              .fontColor(Theme.TEXT_PRIMARY)
              .lineHeight(16)
              .maxLines(2)
              .textOverflow({ overflow: TextOverflow.Ellipsis })
              .padding({ left: 8, right: 8, top: 5, bottom: 5 })
              .backgroundColor(Theme.GLASS_STRONG)
              .borderRadius(9)
              .width('100%')
          }, (p: string, idx: number) => `${idx}_${p}`)
        }
        .padding(9)
        .width('100%')
        .backgroundColor(Theme.HALO_CYAN)
        .borderRadius(12)
      }

      if (this.insightTab === 0) {
        if (this.graphNodes.length === 0) {
          this.EmptyState('正在从发言中构建思维图')
        } else {
          MindMapView({ nodes: $graphNodes })
            .layoutWeight(1)
        }
      } else {
        if (this.summaries.length === 0 && this.minutes === null) {
          this.EmptyState('AI 正在整理会议要点')
        } else {
          List({ space: 10 }) {
            LazyForEach(this.summaryDS, (s: ChunkSummary) => {
              ListItem() {
                this.SummaryCard(s)
              }
            }, (s: ChunkSummary): string => s.chunkId)
            if (this.minutes !== null) {
              ListItem() {
                MinutesCard({ minutes: this.minutes })
              }
            }
          }
          .layoutWeight(1)
          .width('100%')
        }
      }
    }
    .padding(12)
    .width('100%')
    .height('100%')
    .backgroundColor(Theme.GLASS_CARD)
    .backgroundBlurStyle(BlurStyle.Thin)
    .borderRadius(20)
    .border({ width: 1, color: Theme.GLASS_HIGHLIGHT })
    .shadow({ radius: 20, color: Theme.SHADOW, offsetY: 8 })
  }

  @Builder
  InsightTab(label: string, index: number) {
    Text(label)
      .fontSize(12)
      .fontWeight(this.insightTab === index ? FontWeight.Medium : FontWeight.Normal)
      .fontColor(this.insightTab === index ? Theme.QUANTUM_BLUE : Theme.TEXT_SECONDARY)
      .textAlign(TextAlign.Center)
      .layoutWeight(1)
      .padding({ top: 7, bottom: 7 })
      .backgroundColor(this.insightTab === index ? Theme.GLASS_STRONG : Color.Transparent)
      .borderRadius(11)
      .animation({ duration: 240, curve: Curve.EaseOut })
      .onClick((): void => { this.insightTab = index; })
  }

  @Builder
  SummaryCard(s: ChunkSummary) {
    Column({ space: 6 }) {
      Row() {
        Text(s.topic.length > 0 ? s.topic : '讨论')
          .fontSize(13)
          .fontWeight(FontWeight.Medium)
          .fontColor(Theme.QUANTUM_BLUE)
          .maxLines(1)
          .textOverflow({ overflow: TextOverflow.Ellipsis })
          .layoutWeight(1)
        Text(`${s.keyPoints.length} 要点`)
          .fontSize(10)
          .fontColor(Theme.TEXT_TERTIARY)
      }
      .width('100%')

      ForEach(s.keyPoints.slice(0, 3), (p: string, idx: number) => {
        Text(`• ${p}`)
          .fontSize(12)
          .fontColor(Theme.TEXT_SECONDARY)
          .lineHeight(18)
          .width('100%')
          .maxLines(2)
          .textOverflow({ overflow: TextOverflow.Ellipsis })
      }, (p: string, idx: number) => `${idx}_${p}`)

      if (s.decisions.length > 0) {
        Text(`决议 · ${s.decisions[0]}`)
          .fontSize(11)
          .fontColor(Theme.ACCENT_PURPLE)
          .padding({ left: 8, right: 8, top: 4, bottom: 4 })
          .backgroundColor(Theme.HALO_PURPLE)
          .borderRadius(8)
          .width('100%')
          .maxLines(1)
          .textOverflow({ overflow: TextOverflow.Ellipsis })
      }
    }
    .padding(11)
    .width('100%')
    .backgroundColor(Theme.GLASS_STRONG)
    .borderRadius(14)
    .border({ width: 1, color: Theme.GLASS_BORDER })
    .transition(TransitionEffect.OPACITY.combine(TransitionEffect.translate({ y: 12 })))
  }

  @Builder
  EmptyState(text: string) {
    Column({ space: 12 }) {
      Row({ space: 6 }) {
        ForEach([0, 1, 2], (i: number) => {
          Circle()
            .width(7)
            .height(7)
            .fill(Theme.QUANTUM_BLUE)
            .opacity(this.dots === i ? 1 : 0.25)
            .animation({ duration: 300, curve: Curve.EaseInOut })
        }, (i: number) => `${i}`)
      }
      Text(text)
        .fontSize(12)
        .fontColor(Theme.TEXT_SECONDARY)
    }
    .width('100%')
    .layoutWeight(1)
    .justifyContent(FlexAlign.Center)
  }
}
