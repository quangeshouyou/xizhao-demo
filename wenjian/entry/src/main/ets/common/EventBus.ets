// 轻量事件总线：Agent 与页面层之间的松耦合通信底座。
type Handler = (payload: ESObject) => Promise<void> | void;

interface Subscription {
  topic: string;
  handler: Handler;
  once: boolean;
}

class EventBusImpl {
  private subs: Map<string, Subscription[]> = new Map();

  on(topic: string, handler: Handler): void {
    let list = this.subs.get(topic);
    if (list === undefined) {
      list = [];
      this.subs.set(topic, list);
    }
    list.push({ topic: topic, handler: handler, once: false });
  }

  once(topic: string, handler: Handler): void {
    let list = this.subs.get(topic);
    if (list === undefined) {
      list = [];
      this.subs.set(topic, list);
    }
    list.push({ topic: topic, handler: handler, once: true });
  }

  off(topic: string, handler: Handler): void {
    const list = this.subs.get(topic);
    if (list === undefined) {
      return;
    }
    const kept: Subscription[] = [];
    for (const sub of list) {
      if (sub.handler !== handler) {
        kept.push(sub);
      }
    }
    this.subs.set(topic, kept);
  }

  /**
   * 同步触发：处理器以非阻塞方式启动（若返回 Promise 则挂接异常捕获），
   * 绝不阻塞音频帧 / UI 线程。真正的并发治理在 AgentBus 调度器完成。
   */
  emit(topic: string, payload: ESObject): void {
    const list = this.subs.get(topic);
    if (list === undefined) {
      return;
    }
    const snapshot: Subscription[] = list.slice();
    for (const sub of snapshot) {
      // 一次性订阅在调用前先摘除，避免处理器内递归 emit 同一主题时重复触发
      if (sub.once) {
        this.removeSubscription(topic, sub);
      }
      this.invokeSafe(sub.topic, sub.handler, payload);
    }
  }

  /** 并行扇出并等待全部完成（含异步处理器），单个失败不影响其他。 */
  async emitAsync(topic: string, payload: ESObject): Promise<void> {
    const list = this.subs.get(topic);
    if (list === undefined) {
      return;
    }
    const snapshot: Subscription[] = list.slice();
    const tasks: Promise<void>[] = [];
    for (const sub of snapshot) {
      if (sub.once) {
        this.removeSubscription(topic, sub);
      }
      tasks.push(this.invokeAsync(sub.topic, sub.handler, payload));
    }
    await Promise.all(tasks);
  }

  private removeSubscription(topic: string, target: Subscription): void {
    const current: Subscription[] | undefined = this.subs.get(topic);
    if (current === undefined) {
      return;
    }
    const keep: Subscription[] = [];
    for (const sub of current) {
      if (sub !== target) {
        keep.push(sub);
      }
    }
    this.subs.set(topic, keep);
  }

  private invokeSafe(topic: string, handler: Handler, payload: ESObject): void {
    try {
      const ret: Promise<void> | void = handler(payload);
      if (ret !== undefined) {
        (ret as Promise<void>).catch((e: Object): void => {
          console.error(`[EventBus] async handler rejection on ${topic}: ${EventBusImpl.errText(e)}`);
        });
      }
    } catch (e) {
      console.error(`[EventBus] handler error on ${topic}: ${EventBusImpl.errText(e as Object)}`);
    }
  }

  private async invokeAsync(topic: string, handler: Handler, payload: ESObject): Promise<void> {
    try {
      const ret: Promise<void> | void = handler(payload);
      if (ret !== undefined) {
        await (ret as Promise<void>);
      }
    } catch (e) {
      console.error(`[EventBus] async handler error on ${topic}: ${EventBusImpl.errText(e as Object)}`);
    }
  }

  private static errText(e: Object): string {
    if (e instanceof Error) {
      return e.message;
    }
    if (typeof e === 'string') {
      return e as string;
    }
    try {
      return JSON.stringify(e);
    } catch (err) {
      return 'unknown error';
    }
  }

  clear(): void {
    this.subs.clear();
  }
}

export const eventBus: EventBusImpl = new EventBusImpl();

/** 事件主题常量，避免魔法字符串 */
export class Topics {
  static readonly MEETING_START = 'meeting.start';
  static readonly MEETING_STOP = 'meeting.stop';
  static readonly MEETING_PAUSE = 'meeting.pause';
  static readonly MEETING_RESUME = 'meeting.resume';
  static readonly AUDIO_FRAME = 'audio.frame';
  static readonly AUDIO_LEVEL = 'audio.level';
  static readonly VAD_SEGMENT = 'vad.segment';
  static readonly SPEAKER_CHANGE = 'speaker.change';
  static readonly ASR_PARTIAL = 'asr.partial';
  static readonly ASR_FINAL = 'asr.final';
  static readonly CHUNK_READY = 'chunk.ready';
  static readonly SUMMARY_READY = 'summary.ready';
  static readonly ACTION_READY = 'action.ready';
  static readonly GRAPH_DELTA = 'graph.delta';
  static readonly UPLOAD_FILE = 'upload.file';
  static readonly MULTIMODAL_READY = 'multimodal.ready';
  static readonly QA_ALERT = 'qa.alert';
  /** 确定性质控告警（与 QA_ALERT 语义分离，不触发页面语音异常提示） */
  static readonly QC_ALERT = 'qc.alert';
  /** 网络可用性变化（NetworkKit 监听结果，{ online: boolean }） */
  static readonly NETWORK_STATE = 'network.state';
  static readonly QA_PASS = 'qa.pass';
  static readonly MINUTES_FINALIZE = 'meeting.finalize';
  static readonly MEETING_FINALIZE = 'meeting.finalize';
  static readonly NAV_MINUTES = 'nav.minutes';
  static readonly SCREEN_TEXT = 'screen.text';
  static readonly VISION_READY = 'vision.ready';
  static readonly AGENT_PROGRESS = 'agent.progress';
  static readonly TRANSCRIPT_SEARCH = 'transcript.search';
  static readonly UI_COMMAND = 'ui.command';
  static readonly MINUTES_READY = 'minutes.ready';
  static readonly PDF_REQUEST = 'pdf.request';
  static readonly SHOW_LEGAL = 'legal.show';
  static readonly SUMMARY_EXPORT_READY = 'summary.export.ready';
  static readonly NAV_VIDEO = 'nav.video';
  /** 统一指令总线导航：{ tab: number, segment?: 'recon'|'capture' } 由 Index 切换底部 Tab */
  static readonly NAV_TAB = 'nav.tab';
  /** 现场页分段切换：{ segment: 'recon'|'capture', source?: 'index' } */
  static readonly SITE_SEGMENT = 'site.segment';
  /** 态势上报活动变化：{ activity, page } */
  static readonly PRESENCE_ACTIVITY = 'presence.activity';
  /** 应用前后台变化：{ foreground: boolean } */
  static readonly PRESENCE_FOREGROUND = 'presence.foreground';
  /** 犀照智能提示设置变更：{ enabled, dnd } */
  static readonly PRESENCE_SETTINGS = 'presence.settings';
  /** 设置页分组聚焦/展开：{ group: 'common'|'ai'|'voice'|'sync'|'perm'|'advanced' } */
  static readonly SETTINGS_FOCUS = 'settings.focus';
  /** 外部请求保存设置（设置页监听后执行真实保存） */
  static readonly SETTINGS_SAVE = 'settings.save';
  /** 交互权限变更：{ source, action, value } */
  static readonly PERM_CHANGED = 'perm.changed';
  /** 采集增强设置变更：{ perf_choice?, low_mode?, exif_strip? } */
  static readonly CAPTURE_SETTINGS_CHANGED = 'capture.settings.changed';
  /** 质控面板动作：{ action: 'toggle'|'expand'|'collapse'|'ignore_all' } */
  static readonly QC_ACTION = 'qc.action';
  static readonly FINAL_SUMMARY_READY = 'minutes.final.summary';
  static readonly GAP_ANALYSIS_READY = 'minutes.gap.analysis';
  static readonly MINUTES_UPDATED = 'minutes.updated';
  static readonly TASK_DISPATCH = 'task.dispatch';
  static readonly CONTEXT_CHANGED = 'context.changed';
  /** 当前关联案件切换：{ caseId, caseTitle }，页面层据此刷新案件缓存 */
  static readonly CASE_CHANGED = 'case.changed';
  static readonly TRACE_APPEND = 'trace.append';
  // v3.0 新增：会中交互 / 意图 / 视频流水线
  static readonly INTENT_PARSED = 'intent.parsed';
  static readonly INTERACTION_APPLIED = 'interaction.applied';
  static readonly VIDEO_GENERATE = 'video.generate';
  static readonly STORYBOARD_READY = 'storyboard.ready';
  static readonly TTS_SYNTHESIZE = 'tts.synthesize';
  static readonly VIDEO_RENDER = 'video.render';
  static readonly NARRATION_READY = 'narration.ready';
  static readonly RENDER_READY = 'render.ready';
  static readonly VIDEO_READY = 'video.ready';
}
