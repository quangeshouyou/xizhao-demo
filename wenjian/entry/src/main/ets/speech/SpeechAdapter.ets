// 语音适配层：统一屏蔽豆包 API / DeepSeek 分段 / 端侧 Core Speech Kit 差异。
// 选择顺序：豆包流式（实时）→ DeepSeek/豆包 flash 分段 → 端侧 CoreSpeechKit；
// 无网络、鉴权失败或连接 4s 未建立时自动降级，端侧也未就绪则明确上报可读错误。
import { RecognitionEvent, VadSegmentEvent } from '../data/Models';
import { ApiConfig } from '../adapters/ApiConfig';
import { DoubaoAsrStream, DoubaoAsrConfig } from '../adapters/DoubaoAdapter';
import { eventBus, Topics } from '../common/EventBus';
import { meetingContext } from '../agents/MeetingContext';
import { hilog } from '@kit.PerformanceAnalysisKit';
import { CoreSpeechEngine, CoreAsrCallbacks, CoreProbeResult } from './CoreSpeechEngine';
import { makeUtteranceId } from './CoreAsrLogic';
import { VadSegmenter } from './VadSegmenter';
import { voicePrintEngine } from './VoicePrintEngine';
import { edgeCloudPolicy, TaskKind, DataSensitivity } from '../common/EdgeCloudPolicy';
import { voiceLivenessGuard } from '../voice/VoiceLivenessGuard';
import { DeepSeekAsrSession } from './DeepSeekAsr';
import { networkMonitor } from '../common/NetworkMonitor';

export type AsrBackend = 'doubao' | 'core_speech_kit' | 'sherpa_onnx' | 'deepseek' | 'unavailable';

export interface SpeechCallbacks {
  onPartial: (text: string) => void;
  onFinal: (event: RecognitionEvent) => void;
  onVad: (event: VadSegmentEvent) => void;
  onError: (code: number, message: string) => void;
  onBackend: (backend: AsrBackend) => void;
}

const MAX_SEGMENT_BYTES: number = 16000 * 2 * 30; // 单段声纹音频上限 30s，防长会议内存膨胀
const MAX_SEALED_QUEUE: number = 4;
const LOG_TAG: string = 'XZASR';
const LOG_DOMAIN: number = 0xD000;

export class SpeechAdapter {
  private static instance: SpeechAdapter = new SpeechAdapter();
  private coreEngine: CoreSpeechEngine = new CoreSpeechEngine();
  private vad: VadSegmenter = new VadSegmenter();
  private doubaoStream: DoubaoAsrStream | null = null;
  private deepseekAsr: DeepSeekAsrSession | null = null;
  /** DeepSeek 分段独立代际：每次关闭/重建 startFlash 递增，旧在途结果回调失效 */
  private deepseekSeq: number = 0;
  private callbacks: SpeechCallbacks | null = null;
  private backend: AsrBackend = 'core_speech_kit';
  private sessionId: string = '';
  private running: boolean = false;
  private lastPcm: ArrayBuffer = new ArrayBuffer(0);
  private lastSpeaker: number = 0;
  private commitTimer: number = -1;
  // 按 VAD 分段累积 PCM：final 时用整段音频做声纹/聚类
  private segChunks: Uint8Array[] = [];
  private segBytes: number = 0;
  private sealedQueue: ArrayBuffer[] = [];
  private lastSegPcm: ArrayBuffer = new ArrayBuffer(0);
  private pendingAsrPcm: ArrayBuffer | null = null;
  /** 独立临时会话：不参与全局声纹聚类/说话人编号，也不向全局广播 ASR_FINAL */
  private isolated: boolean = false;
  /** 会话序号：stop/重新 start 后递增，使异步回退/迟到的错误回调失效 */
  private sessionToken: number = 0;
  private hotWords: string[] = [];
  private gotResult: boolean = false;
  private preferredCloud: AsrBackend | null = null;
  private offlineFallback: boolean = false;
  private everTriedDeepSeek: boolean = false;
  private fallbackInProgress: boolean = false;
  private unavailableReason: string = '';
  /** 采集段：每次启动/后端切换/引擎重建生成新 capture_id，旧会话停止后才启动新会话 */
  private captureId: string = '';
  private captureSeq: number = 0;
  private utteranceSeq: number = 0;
  private activeMeetingId: string = '';
  private networkSub: (p: Record<string, Object>) => void = (p): void => {
    const online: boolean = (p['online'] as boolean) ?? true;
    this.handleNetworkChange(online);
  };

  private constructor() {
    // 全局单例：长期监听网络变化，供弱网降级/恢复使用
    eventBus.on(Topics.NETWORK_STATE, this.networkSub);
  }

  static getInstance(): SpeechAdapter {
    return SpeechAdapter.instance;
  }

  /**
   * 创建独立语音会话实例：不共享全局实例的回调/后端/缓冲，
   * 供会中语音指令等临时场景使用，避免覆盖会议全局 SpeechAdapter 回调。
   */
  static createIsolatedSession(): SpeechAdapter {
    const s: SpeechAdapter = new SpeechAdapter();
    // 临时会话不参与全局网络监听，注销构造函数中注册的回调，避免每次新建短暂会话都累积事件总线监听
    eventBus.off(Topics.NETWORK_STATE, s.networkSub);
    s.isolated = true;
    return s;
  }

  /** 选择云端后端（按配置优先级；未配置返回 null） */
  private selectCloudBackend(): AsrBackend | null {
    const cfg = ApiConfig.getInstance().get();
    if (cfg.asrBackend === 'core') {
      return null;
    }
    // 用户选择 DeepSeek 分段（直连豆包 flash）
    if (cfg.asrBackend === 'deepseek' && cfg.doubaoConfigured && cfg.doubaoKey.length > 0) {
      return 'deepseek';
    }
    // 默认：豆包流式大模型 SAUC —— 逐字实时、上下文顺滑、准确率最高
    if (cfg.doubaoConfigured && cfg.doubaoAppId.length > 0 && cfg.doubaoAsrWs.length > 0) {
      return 'doubao';
    }
    // 无 AppId 但有 Key：直连豆包 flash 分段
    if (cfg.doubaoConfigured && cfg.doubaoKey.length > 0 && cfg.asrUrl.length > 0) {
      return 'deepseek';
    }
    // 兼容：直连 ASR 端点
    if (cfg.asrBackend === 'deepseek' && cfg.deepseekConfigured) {
      return 'deepseek';
    }
    return null;
  }

  private canUseDeepSeek(): boolean {
    const cfg = ApiConfig.getInstance().get();
    if (cfg.doubaoConfigured && cfg.doubaoKey.length > 0 && cfg.asrUrl.length > 0) {
      return true;
    }
    return cfg.deepseekConfigured;
  }

  /** 选择后端：云端优先；离线/未配置回退端侧；并预准备端侧引擎作为离线兜底 */
  async prepare(callbacks: SpeechCallbacks, hotWords: string[] = []): Promise<AsrBackend> {
    this.callbacks = callbacks;
    this.hotWords = hotWords.slice();
    const cfg = ApiConfig.getInstance().get();
    const cloudChoice: AsrBackend | null = this.selectCloudBackend();
    this.preferredCloud = cloudChoice;
    this.unavailableReason = '';
    // 用户强制端侧
    if (cfg.asrBackend === 'core') {
      return await this.prepareCore(callbacks, hotWords, true);
    }
    const online: boolean = networkMonitor.isOnline();
    if (!online) {
      // 无网络：不尝试云端，直接端侧离线（若引擎就绪）
      const ready: boolean = await this.prepareCoreStandby(hotWords);
      if (ready) {
        this.backend = 'core_speech_kit';
        callbacks.onBackend('core_speech_kit');
        return 'core_speech_kit';
      }
      this.backend = 'unavailable';
      this.unavailableReason = this.coreEngine.lastError().length > 0
        ? `端侧引擎不支持或初始化失败（${this.coreEngine.lastError()}）` : '端侧离线引擎未就绪';
      callbacks.onBackend('unavailable');
      return 'unavailable';
    }
    if (cloudChoice !== null) {
      this.backend = cloudChoice;
      callbacks.onBackend(cloudChoice);
      // 云端主用时预准备端侧引擎作离线兜底（失败不影响云端，仅记录）
      await this.prepareCoreStandby(hotWords);
      return cloudChoice;
    }
    // 未配置云端：端侧 CoreSpeechKit
    return await this.prepareCore(callbacks, hotWords, true);
  }

  private makeCoreCallbacks(): CoreAsrCallbacks {
    const cb: CoreAsrCallbacks = new CoreAsrCallbacks(
      (text: string): void => {
        if (this.backend === 'core_speech_kit') {
          this.callbacks?.onPartial(text);
        }
      },
      (ev: RecognitionEvent): void => {
        if (this.backend === 'core_speech_kit' || this.running) {
          this.handleFinal(ev);
        }
      },
      (ev: VadSegmentEvent): void => { this.callbacks?.onVad(ev); },
      (code: number, message: string): void => {
        this.handleCoreError(code, message);
      },
      (reason: string): void => {
        // 引擎重建：轮换 capture_id，后续句子使用新的稳定 ID 前缀
        this.rotateCapture('core_speech_kit');
        this.coreEngine.setMetadata(this.activeMeetingId, this.captureId);
        hilog.info(LOG_DOMAIN, LOG_TAG,
          'core engine rebuild capture=%{public}s reason=%{public}s', this.captureId, reason);
      }
    );
    return cb;
  }

  /** 生成新的采集段 ID（后端切换/引擎重建时递增） */
  private rotateCapture(backend: AsrBackend): void {
    this.captureSeq++;
    const b: string = backend === 'unavailable' ? 'none' : backend;
    this.captureId = `cap_${b}_${this.captureSeq}`;
    this.utteranceSeq = 0;
  }

  /** 端侧引擎错误处理：会话超限等可恢复错误仅提示；重建失败/不可用时降级为仅录音 */
  private handleCoreError(code: number, message: string): void {
    console.error(`[SpeechAdapter] core error ${code}: ${message}`);
    hilog.error(LOG_DOMAIN, LOG_TAG, 'adapter core error code=%{public}d msg=%{public}s', code, message);
    if (!this.coreEngine.isReady()) {
      this.onCoreUnavailable(code, message);
      return;
    }
    // 引擎仍在（已内部轮换或正在重建）：通知含原始码，不中断会议
    const notice: string = code === 1002200003
      ? '端侧识别会话到达时长上限，已自动无缝续接'
      : `端侧引擎已自动恢复（原始错误 ${code}）`;
    eventBus.emit(Topics.CONTEXT_CHANGED, { notice: notice });
  }

  /** 端侧引擎不可用：停止会话并明确降级为仅录音（由 MicCapturer 保存 16k WAV） */
  private onCoreUnavailable(code: number, message: string): void {
    if (this.backend !== 'core_speech_kit') {
      return;
    }
    this.backend = 'unavailable';
    this.unavailableReason = `端侧引擎错误 ${code}: ${message}`;
    this.closeCloud();
    this.callbacks?.onBackend('unavailable');
    const msg: string = `端侧语音识别不可用（${code} ${message}），已切换为仅录音模式`;
    console.error(`[SpeechAdapter] ${msg}`);
    this.callbacks?.onError(code, msg);
    eventBus.emit(Topics.CONTEXT_CHANGED, {
      asrBackend: 'unavailable', offlineMode: !networkMonitor.isOnline(),
      notice: '语音识别不可用，已切换为仅录音（音频保存为 16k WAV）'
    });
  }

  /** 预准备端侧引擎（不改变当前后端、不弹错误） */
  private async prepareCoreStandby(hotWords: string[]): Promise<boolean> {
    try {
      const ok: boolean = await this.coreEngine.prepare(this.makeCoreCallbacks(), hotWords);
      if (!ok) {
        console.warn(`[SpeechAdapter] 端侧引擎未就绪：${this.coreEngine.lastError()}`);
      }
      return ok;
    } catch (e) {
      console.error(`[SpeechAdapter] 端侧引擎准备异常：${JSON.stringify(e)}`);
      return false;
    }
  }

  private async prepareCore(callbacks: SpeechCallbacks, hotWords: string[],
    announce: boolean): Promise<AsrBackend> {
    const ready: boolean = await this.prepareCoreStandby(hotWords);
    if (announce) {
      if (ready) {
        this.backend = 'core_speech_kit';
        callbacks.onBackend('core_speech_kit');
        return 'core_speech_kit';
      }
      this.backend = 'unavailable';
      this.unavailableReason = this.coreEngine.lastError().length > 0
        ? `端侧引擎不支持或初始化失败（${this.coreEngine.lastError()}）` : '端侧离线引擎未就绪';
      callbacks.onBackend('unavailable');
      return 'unavailable';
    }
    return ready ? 'core_speech_kit' : 'unavailable';
  }

  /** 端侧引擎是否已就绪（设置页显示 / 降级判断） */
  isCoreReady(): boolean {
    return this.coreEngine.isReady();
  }

  /** 端侧引擎最近一次失败原因 */
  coreEngineError(): string {
    return this.coreEngine.lastError();
  }

  /** 设置页“检测端侧引擎”：尝试初始化并返回是否就绪 */
  async probeCoreEngine(): Promise<boolean> {
    const res: CoreProbeResult = await this.probeCoreEngineDetail();
    return res.ready;
  }

  /** 真实探针：canIUse 能力 / 引擎创建结果 / 离线 zh-CN 语言支持 */
  async probeCoreEngineDetail(): Promise<CoreProbeResult> {
    try {
      if (!this.coreEngine.isReady()) {
        const ok: boolean = await this.coreEngine.prepare(this.makeCoreCallbacks(), []);
        hilog.info(LOG_DOMAIN, LOG_TAG, 'probe prepare=%{public}s', ok ? 'ok' : 'fail');
      }
      const res: CoreProbeResult = await this.coreEngine.probeDetail();
      hilog.info(LOG_DOMAIN, LOG_TAG,
        'probe canUse=%{public}s created=%{public}s zhOffline=%{public}s langs=%{public}s err=%{public}s',
        res.canUse ? 'true' : 'false', res.engineCreated ? 'true' : 'false',
        res.supportsZhOffline ? 'true' : 'false', res.languages.join(','), res.error);
      return res;
    } catch (e) {
      console.error(`[SpeechAdapter] probeCore ${JSON.stringify(e)}`);
      const fail: CoreProbeResult = {
        canUse: CoreSpeechEngine.canUseCoreSpeech(),
        engineCreated: false, ready: false, supportsZhOffline: false, languages: [],
        error: `${e}`
      };
      return fail;
    }
  }

  /** 累积当前 VAD 段音频（分片拷贝，避免底层缓冲被复用） */
  private appendSegmentPcm(pcm: ArrayBuffer): void {
    if (pcm.byteLength === 0) {
      return;
    }
    const src: Uint8Array = new Uint8Array(pcm);
    const copy: Uint8Array = new Uint8Array(src.length);
    copy.set(src);
    this.segChunks.push(copy);
    this.segBytes += copy.length;
    // 超长段裁剪最旧音频，控制内存
    while (this.segBytes > MAX_SEGMENT_BYTES && this.segChunks.length > 1) {
      const dropped: Uint8Array | undefined = this.segChunks.shift();
      if (dropped !== undefined) {
        this.segBytes -= dropped.length;
      }
    }
  }

  /** 当前 VAD 段结束：封存整段 PCM 供对应 final 做声纹/聚类 */
  private sealSegment(): void {
    if (this.segBytes <= 0) {
      return;
    }
    const merged: Uint8Array = new Uint8Array(this.segBytes);
    let off: number = 0;
    for (const c of this.segChunks) {
      merged.set(c, off);
      off += c.length;
    }
    const all: ArrayBuffer = new ArrayBuffer(merged.length);
    new Uint8Array(all).set(merged);
    this.lastSegPcm = all;
    this.sealedQueue.push(all);
    if (this.sealedQueue.length > MAX_SEALED_QUEUE) {
      this.sealedQueue.shift();
    }
    this.segChunks = [];
    this.segBytes = 0;
  }

  /** 取本次 final 对应的整段音频；无封存段时退回最近音频帧 */
  private takeSegmentPcm(): ArrayBuffer {
    if (this.pendingAsrPcm !== null) {
      const p: ArrayBuffer = this.pendingAsrPcm;
      this.pendingAsrPcm = null;
      return p;
    }
    if (this.sealedQueue.length > 0) {
      const p: ArrayBuffer | undefined = this.sealedQueue.shift();
      if (p !== undefined) {
        return p;
      }
    }
    return this.lastPcm;
  }

  private resetSegmentBuffers(): void {
    this.segChunks = [];
    this.segBytes = 0;
    this.sealedQueue = [];
    this.lastSegPcm = new ArrayBuffer(0);
    this.pendingAsrPcm = null;
    this.lastPcm = new ArrayBuffer(0);
    if (this.commitTimer >= 0) {
      clearTimeout(this.commitTimer);
      this.commitTimer = -1;
    }
  }

  /** 统一处理最终识别结果：叠加声纹身份 / 匿名说话人聚类后上报 */
  private handleFinal(ev: RecognitionEvent): void {
    // 元数据：capture_id / engine / 稳定句子 ID（<meetingId>:<captureId>:<seq>）
    const cap: string = ev.captureId !== undefined && ev.captureId.length > 0 ? ev.captureId : this.captureId;
    const eng: string = ev.engine !== undefined && ev.engine.length > 0 ? ev.engine : this.backend;
    ev.captureId = cap;
    ev.engine = eng;
    const stablePrefix: string = `${this.activeMeetingId}:${cap}:`;
    if (ev.utteranceId.indexOf(stablePrefix) !== 0) {
      this.utteranceSeq++;
      ev.utteranceId = makeUtteranceId(this.activeMeetingId, cap, this.utteranceSeq);
    }
    // 声纹需要足够长的样本（≥0.5 秒）；使用按 VAD 段累积的整段音频
    const pcm: ArrayBuffer = this.takeSegmentPcm();
    let resolved: number = -1;
    let confidence: number | undefined = undefined;
    if (this.isolated) {
      // 临时指令会话：不做声纹识别/聚类，不污染会议全局说话人状态
      resolved = 0;
      this.lastPcm = new ArrayBuffer(0);
      this.callbacks?.onFinal(ev);
      return;
    }
    if (pcm.byteLength >= 16000) {
      const liveness = voiceLivenessGuard.checkReplay(pcm);
      const r = voicePrintEngine.identify(pcm);
      if (liveness.isLive && r.accepted && r.speakerIndex >= 0) {
        // 已注册身份且通过活体检测：采用命名身份
        resolved = r.speakerIndex;
        confidence = r.similarity;
      } else {
        // 未注册/未通过活体：走匿名在线聚类，保证仍能区分"不同的人"
        const c: number = voicePrintEngine.cluster(pcm);
        if (c >= 0) {
          resolved = c;
          confidence = liveness.isLive ? 0.6 : 0.2;
        }
      }
    }
    // SpeakerIndex 回退：本段无效时沿用后端值或上一位说话人，绝不写入 -1 造成错乱
    if (resolved < 0) {
      if (ev.speakerIndex !== undefined && ev.speakerIndex >= 0) {
        resolved = ev.speakerIndex;
      } else {
        resolved = this.lastSpeaker >= 0 ? this.lastSpeaker : 0;
      }
    }
    ev.speakerIndex = resolved;
    if (confidence !== undefined) {
      ev.voicePrintConfidence = confidence;
    }
    this.lastSpeaker = resolved;
    // 本段已消费：清空当前音频缓存，避免污染下一句
    this.lastPcm = new ArrayBuffer(0);
    this.callbacks?.onFinal(ev);
    eventBus.emit(Topics.ASR_FINAL, {
      chunkId: ev.utteranceId, utteranceId: ev.utteranceId,
      text: ev.text, revision: 1, isFinal: true,
      speakerIndex: resolved,
      startTimeMs: ev.startTimeMs, endTimeMs: ev.endTimeMs
    });
  }

  /** 用户半自动标记：把最近一段音频注册为指定说话人的声纹 */
  enrollCurrentSpeaker(speakerIndex: number): void {
    const pcm: ArrayBuffer = this.lastSegPcm.byteLength > 0 ? this.lastSegPcm : this.lastPcm;
    if (pcm.byteLength > 0) {
      voicePrintEngine.enroll(speakerIndex, pcm);
    }
  }

  private isActive(token: number): boolean {
    return this.running && token === this.sessionToken;
  }

  private closeDeepSeek(): void {
    this.deepseekSeq++;
    if (this.deepseekAsr !== null) {
      this.deepseekAsr.abort();
      this.deepseekAsr = null;
    }
  }

  private isActiveDeepSeek(token: number, epoch: number): boolean {
    return this.isActive(token) && epoch === this.deepseekSeq;
  }

  private closeDoubao(): void {
    if (this.commitTimer >= 0) {
      clearTimeout(this.commitTimer);
      this.commitTimer = -1;
    }
    if (this.doubaoStream !== null) {
      try {
        this.doubaoStream.close();
      } catch (e) {
        // ignore
      }
      this.doubaoStream = null;
    }
  }

  /** 关闭云端连接并停止其重连定时器（离线降级/切换时调用） */
  private closeCloud(): void {
    this.closeDoubao();
    this.closeDeepSeek();
  }

  /** 开始识别 */
  async start(hotWords: string[] = []): Promise<void> {
    if (this.callbacks === null) {
      return;
    }
    // 清理上一会话可能残留的连接/分段器（避免多个流并存导致序号错乱）
    this.closeCloud();
    this.sessionToken++;
    const token: number = this.sessionToken;
    this.hotWords = hotWords.slice();
    this.running = true;
    this.lastSpeaker = 0;
    this.gotResult = false;
    this.everTriedDeepSeek = false;
    this.fallbackInProgress = false;
    this.unavailableReason = '';
    this.offlineFallback = !networkMonitor.isOnline() && this.preferredCloud !== null;
    this.resetSegmentBuffers();
    this.vad.reset();
    this.sessionId = `mm_${Date.now().toString(36)}`;
    this.activeMeetingId = meetingContext.meeting?.id ?? '';
    this.rotateCapture(this.backend);

    if (this.backend === 'unavailable') {
      this.running = false;
      const offline: boolean = !networkMonitor.isOnline();
      const reason: string = this.unavailableReason.length > 0
        ? this.unavailableReason : '识别引擎未配置或初始化失败';
      const msg: string = offline
        ? `语音识别不可用：当前无网络且端侧离线引擎未就绪（${reason}）`
        : `语音识别不可用：${reason}`;
      console.error(`[SpeechAdapter] ${msg}`);
      this.callbacks?.onError(1001, msg);
      eventBus.emit(Topics.CONTEXT_CHANGED, {
        asrBackend: 'unavailable', offlineMode: offline,
        notice: offline ? '端侧离线引擎未就绪，语音识别不可用' : '语音识别不可用'
      });
      return;
    }
    if (this.backend === 'deepseek') {
      this.startFlash();
      return;
    }
    if (this.backend === 'doubao') {
      this.startDoubao();
      return;
    }
    // 端侧 Core Speech Kit：未就绪不得静默成功，必须上报明确错误事件
    if (!this.coreEngine.isReady()) {
      const message: string = '端侧语音识别引擎未就绪（Core Speech Kit 初始化失败或设备不支持）';
      this.running = false;
      this.backend = 'unavailable';
      this.callbacks?.onBackend('unavailable');
      console.error(`[SpeechAdapter] ${message}`);
      this.callbacks?.onError(1001, message);
      eventBus.emit(Topics.CONTEXT_CHANGED, {
        asrBackend: 'unavailable', offlineMode: true, notice: message
      });
      return;
    }
    try {
      this.coreEngine.setMetadata(this.activeMeetingId, this.captureId);
      await this.coreEngine.start(this.activeMeetingId, this.captureId);
      hilog.info(LOG_DOMAIN, LOG_TAG, 'core started meeting=%{public}s capture=%{public}s',
        this.activeMeetingId, this.captureId);
      if (this.offlineFallback && token === this.sessionToken) {
        eventBus.emit(Topics.CONTEXT_CHANGED, {
          asrBackend: 'core_speech_kit', offlineMode: true, notice: '已切换端侧离线识别'
        });
      }
    } catch (e) {
      this.running = false;
      this.backend = 'unavailable';
      const err = e as Error;
      const msg: string = err.message !== undefined && err.message.length > 0 ? err.message : '端侧语音识别启动失败';
      this.callbacks?.onBackend('unavailable');
      this.callbacks?.onError(1002, msg);
      eventBus.emit(Topics.CONTEXT_CHANGED, {
        asrBackend: 'unavailable', offlineMode: !networkMonitor.isOnline(),
        notice: '端侧语音识别启动失败，已切换为仅录音（音频保存为 16k WAV）'
      });
    }
  }

  /** 启动豆包流式 SAUC */
  private startDoubao(): void {
    this.closeDoubao();
    const cfg = ApiConfig.getInstance().get();
    // 流式 SAUC 资源（与 flash 的 auc_turbo 不同）
    const streamResource: string = cfg.asrBackend === 'doubao' && cfg.asrResourceId.length > 0 &&
      cfg.asrResourceId.indexOf('sauc') >= 0
      ? cfg.asrResourceId : 'vol.bigasr.sauc.duration';
    const doubaoCfg: DoubaoAsrConfig = {
      language: cfg.asrLanguage.length > 0 ? cfg.asrLanguage : 'zh-CN', hotWords: this.hotWords,
      appId: cfg.doubaoAppId, accessToken: cfg.doubaoKey, resourceId: streamResource
    };
    const token: number = this.sessionToken;
    const self = this;
    this.gotResult = false;
    this.doubaoStream = new DoubaoAsrStream(doubaoCfg, {
      onPartial: (text: string): void => {
        if (!self.isActive(token)) {
          return;
        }
        self.gotResult = true;
        self.callbacks?.onPartial(text);
      },
      onFinal: (ev: RecognitionEvent): void => {
        if (!self.isActive(token)) {
          return;
        }
        self.gotResult = true;
        self.handleFinal(ev);
      },
      onError: (code: number, message: string): void => {
        console.error(`[Doubao ASR] error ${code} ${message}`);
        // 会话已停止/已切换后忽略迟到的错误回调，避免停止流程中又拉起新会话
        if (!self.isActive(token)) {
          return;
        }
        // 已有识别结果时由 Adapter 内部静默重连，不向用户弹错误；
        // 首连完全失败才触发回退链（DeepSeek → 端侧 CoreSpeechKit → 可读错误）。
        if (!self.gotResult) {
          self.handleCloudFailure('doubao', message.length > 0 ? message : `豆包错误 ${code}`);
        }
      },
      onOpen: (): void => { console.info('[Doubao ASR] connected'); },
      onClose: (): void => { console.info('[Doubao ASR] closed'); }
    });
    this.doubaoStream.connect(cfg.doubaoAsrWs);
  }

  /** 豆包 flash / DeepSeek 分段识别（直连） */
  private startFlash(): void {
    this.closeDeepSeek();
    const token: number = this.sessionToken;
    const epoch: number = this.deepseekSeq;
    const self = this;
    const session: DeepSeekAsrSession = new DeepSeekAsrSession();
    this.deepseekAsr = session;
    session.start((text: string, startMs: number, endMs: number): void => {
      if (!self.isActiveDeepSeek(token, epoch)) {
        return;
      }
      self.gotResult = true;
      const ev: RecognitionEvent = {
        utteranceId: `ds_${Date.now()}`,
        text: text,
        isFinal: true,
        startTimeMs: startMs,
        endTimeMs: endMs,
        language: 'zh-CN'
      };
      self.handleFinal(ev);
    }, (pcm: ArrayBuffer): void => {
      if (!self.isActiveDeepSeek(token, epoch)) {
        return;
      }
      // 整段音频用于声纹聚类：作为本次 final 的权威段音频（避免与 VAD 封存队列重复消费）
      self.pendingAsrPcm = pcm;
      self.sealedQueue = [];
      self.lastSegPcm = pcm;
    }, (message: string): void => {
      if (!self.isActiveDeepSeek(token, epoch)) {
        return;
      }
      if (!self.gotResult) {
        self.handleCloudFailure('deepseek', `分段识别失败：${message}`);
      } else {
        console.warn(`[SpeechAdapter] deepseek chunk failed: ${message}`);
      }
    });
  }

  /** 云端识别失败：豆包流式 → DeepSeek 分段 → 端侧 CoreSpeechKit → 可读错误 */
  private handleCloudFailure(from: AsrBackend, reason: string): void {
    if (!this.running || this.backend !== from || this.fallbackInProgress) {
      return;
    }
    this.fallbackInProgress = true;
    try {
      if (from === 'doubao') {
        this.closeDoubao();
        if (!this.everTriedDeepSeek && networkMonitor.isOnline() && this.canUseDeepSeek()) {
          this.everTriedDeepSeek = true;
          this.backend = 'deepseek';
          this.gotResult = false;
          this.callbacks?.onBackend('deepseek');
          this.startFlash();
          return;
        }
        this.fallbackToCoreOrError(reason);
        return;
      }
      if (from === 'deepseek') {
        this.closeDeepSeek();
        this.fallbackToCoreOrError(reason);
      }
    } finally {
      this.fallbackInProgress = false;
    }
  }

  /** 切换到端侧识别：生成新 capture_id，旧会话已停止后启动新会话 */
  private startCoreCapture(offline: boolean, notice: string): void {
    this.rotateCapture('core_speech_kit');
    const token: number = this.sessionToken;
    this.coreEngine.setMetadata(this.activeMeetingId, this.captureId);
    hilog.info(LOG_DOMAIN, LOG_TAG, 'switch to core capture=%{public}s meeting=%{public}s',
      this.captureId, this.activeMeetingId);
    this.coreEngine.start(this.activeMeetingId, this.captureId).then((): void => {
      if (!this.isActive(token)) {
        return;
      }
      eventBus.emit(Topics.CONTEXT_CHANGED, {
        asrBackend: 'core_speech_kit', offlineMode: offline, notice: notice
      });
    }).catch((e: Error): void => {
      if (!this.isActive(token)) {
        return;
      }
      const msg: string = e.message !== undefined && e.message.length > 0 ? e.message : '端侧语音识别启动失败';
      this.backend = 'unavailable';
      this.callbacks?.onBackend('unavailable');
      this.callbacks?.onError(1002, msg);
      eventBus.emit(Topics.CONTEXT_CHANGED, {
        asrBackend: 'unavailable', offlineMode: offline,
        notice: '端侧语音识别启动失败，已切换为仅录音（音频保存为 16k WAV）'
      });
    });
  }

  /** 最终降级：端侧就绪则切端侧并提示；否则明确上报可读错误事件（不静默） */
  private fallbackToCoreOrError(reason: string): void {
    this.closeCloud();
    this.gotResult = false;
    const offline: boolean = !networkMonitor.isOnline();
    this.unavailableReason = reason;
    if (this.coreEngine.isReady()) {
      this.backend = 'core_speech_kit';
      this.callbacks?.onBackend('core_speech_kit');
      const notice: string = offline
        ? '已切换端侧离线识别'
        : `云端识别失败，已切换端侧离线识别（${reason}）`;
      this.startCoreCapture(offline, notice);
      return;
    }
    this.backend = 'unavailable';
    this.callbacks?.onBackend('unavailable');
    const msg: string = offline
      ? '语音识别不可用：当前无网络且端侧离线引擎未就绪'
      : `语音识别不可用：${reason.length > 0 ? reason : '云端连接失败'}，且端侧离线引擎未就绪`;
    console.error(`[SpeechAdapter] ${msg}`);
    this.callbacks?.onError(1003, msg);
    eventBus.emit(Topics.CONTEXT_CHANGED, {
      asrBackend: 'unavailable', offlineMode: offline,
      notice: offline ? '端侧离线引擎未就绪，语音识别不可用，已切换为仅录音' : '云端与端侧识别均不可用，已切换为仅录音'
    });
  }

  /** 网络变化：离线暂停云端并切端侧；恢复后提示并尝试恢复云端 */
  private handleNetworkChange(online: boolean): void {
    if (!online) {
      if (!this.running) {
        return;
      }
      if (this.backend === 'doubao' || this.backend === 'deepseek') {
        const prev: AsrBackend = this.backend;
        this.preferredCloud = prev;
        this.offlineFallback = true;
        this.unavailableReason = '网络不可用';
        // 关闭云端流/中止在途请求，暂停云端重试；重连定时器一并清理
        this.closeCloud();
        this.gotResult = false;
        this.everTriedDeepSeek = false;
        if (this.coreEngine.isReady()) {
          this.backend = 'core_speech_kit';
          this.callbacks?.onBackend('core_speech_kit');
          this.startCoreCapture(true, '已切换端侧离线识别');
        } else {
          this.backend = 'unavailable';
          this.callbacks?.onBackend('unavailable');
          const msg: string = '网络不可用且端侧离线引擎未就绪，语音识别不可用';
          console.error(`[SpeechAdapter] ${msg}`);
          this.callbacks?.onError(1004, msg);
          eventBus.emit(Topics.CONTEXT_CHANGED, {
            asrBackend: 'unavailable', offlineMode: true,
            notice: '网络不可用，端侧离线引擎未就绪，已切换为仅录音'
          });
        }
      }
      return;
    }
    // 网络恢复：若此前因断网切到端侧/不可用，则提示并可恢复云端
    if (this.running && this.offlineFallback &&
      (this.backend === 'core_speech_kit' || this.backend === 'unavailable')) {
      void this.resumeCloudFromOffline();
    }
  }

  private async resumeCloudFromOffline(): Promise<void> {
    if (!this.running) {
      return;
    }
    this.offlineFallback = false;
    if (this.backend === 'core_speech_kit') {
      // 旧端侧会话完全停止（finish/onComplete）后才启动云端新会话
      await this.coreEngine.stop();
    }
    if (!this.running) {
      return;
    }
    const choice: AsrBackend | null = this.selectCloudBackend();
    if (choice === null) {
      eventBus.emit(Topics.CONTEXT_CHANGED, {
        asrBackend: this.backend, offlineMode: false, notice: '网络已恢复'
      });
      return;
    }
    this.gotResult = false;
    this.everTriedDeepSeek = false;
    this.backend = choice;
    this.rotateCapture(choice);
    this.callbacks?.onBackend(choice);
    eventBus.emit(Topics.CONTEXT_CHANGED, {
      asrBackend: choice, offlineMode: false, notice: '网络已恢复，已恢复云端识别'
    });
    if (choice === 'doubao') {
      this.startDoubao();
    } else {
      this.startFlash();
    }
  }

  /** 写入音频帧：VAD 端侧分段始终生效；豆包通道上传原始 PCM */
  writeAudio(pcm: ArrayBuffer): void {
    if (pcm.byteLength === 0) {
      return;
    }
    this.lastPcm = pcm;
    this.appendSegmentPcm(pcm);
    // VAD 与后端无关，始终做端侧辅助分段（仅本地计算，不上传）
    const segs: VadSegmentEvent[] = this.vad.feed(pcm, Date.now());
    if (segs.length > 0) {
      this.sealSegment();
      for (const seg of segs) {
        this.callbacks?.onVad(seg);
      }
    }
    // 端侧 CoreSpeechKit：SDK 无内置录音，由外部麦克风/音轨通过 writeAudio 喂入 PCM
    if (this.backend === 'core_speech_kit') {
      this.coreEngine.writeAudio(pcm);
      if (segs.length > 0) {
        // 本地 VAD 静音边界同步给端侧引擎，用于 45s 软轮换判断
        this.coreEngine.notifySilenceBoundary();
      }
      return;
    }
    if (this.backend === 'deepseek') {
      if (this.deepseekAsr !== null) {
        // 先入队当前帧再冲刷，保证 VAD 句尾最后一帧不丢
        this.deepseekAsr.push(pcm);
        if (segs.length > 0) {
          this.deepseekAsr.flushNow();
        }
      }
      return;
    }
    if (this.backend === 'unavailable') {
      return;
    }
    if (segs.length > 0 && this.backend === 'doubao' && this.doubaoStream !== null) {
      // VAD 停顿后再等 400ms 提交，让服务端补全句尾，避免截断
      if (this.commitTimer >= 0) {
        clearTimeout(this.commitTimer);
      }
      this.commitTimer = setTimeout((): void => {
        this.commitTimer = -1;
        if (this.doubaoStream !== null && this.running) {
          this.doubaoStream.commit();
        }
      }, 400);
    }
    if (this.backend === 'doubao' && this.doubaoStream !== null) {
      const cfg = ApiConfig.getInstance().get();
      const apiAuthorized: boolean = cfg.doubaoConfigured && cfg.doubaoKey.length > 0;
      if (edgeCloudPolicy.guardCloudUpload(TaskKind.ASR, DataSensitivity.SENSITIVE, apiAuthorized)) {
        this.doubaoStream.sendAudio(pcm);
      }
    }
  }

  /**
   * 是否需要由外部麦克风采集：
   * 云端 ASR 与端侧 Core Speech Kit 都需要外部送入 PCM（SDK 只有 writeAudio，无内置采集）；
   * 仅录音模式（unavailable）同样由 MicCapturer 采集并保存 16k WAV。
   */
  needsExternalMic(): boolean {
    return true;
  }

  /** 当前是否处于仅录音模式（ASR 完全不可用，由 MicCapturer 保存 16k WAV） */
  isRecordOnly(): boolean {
    return this.backend === 'unavailable';
  }

  async stop(): Promise<void> {
    if (!this.running) {
      this.closeCloud();
      if (this.isolated) {
        this.coreEngine.release();
      }
      return;
    }
    this.running = false;
    // 使所有异步回退/迟到回调失效，避免停止后又被拉起新会话
    this.sessionToken++;
    this.fallbackInProgress = false;
    // 冲刷 VAD 尾段，避免最后一句被丢弃
    const tail: VadSegmentEvent[] = this.vad.flush(Date.now());
    if (tail.length > 0) {
      this.sealSegment();
      for (const seg of tail) {
        this.callbacks?.onVad(seg);
      }
    }
    if (this.backend === 'deepseek' && this.deepseekAsr !== null) {
      await this.deepseekAsr.stop();
      this.deepseekAsr = null;
    } else if (this.backend === 'doubao' && this.doubaoStream !== null) {
      if (this.commitTimer >= 0) {
        clearTimeout(this.commitTimer);
        this.commitTimer = -1;
      }
      const stream: DoubaoAsrStream = this.doubaoStream;
      stream.commit();
      stream.finish();
      // 先等待服务端结束帧/连接关闭（带超时），再补一次 commit 收取尾句，最后关闭
      await stream.waitClosed(1500);
      stream.commit();
      stream.close();
      this.doubaoStream = null;
    } else if (this.backend === 'core_speech_kit') {
      // 等待 finish/onComplete 尾句回调后再返回
      await this.coreEngine.stop();
    }
    // 端侧会话兜底停止（后端可能已因错误切到 unavailable，但引擎仍在）
    if (this.backend !== 'core_speech_kit') {
      try {
        await this.coreEngine.stop();
      } catch (e) {
        console.error(`[SpeechAdapter] core stop fallback: ${JSON.stringify(e)}`);
      }
    }
    // 隔离会话结束后完整释放端侧引擎（云端主用时也会预准备端侧兜底引擎，避免每次临时会话泄漏）
    if (this.isolated) {
      this.coreEngine.release();
    }
    // 关闭可能残留的其它云端会话
    this.closeCloud();
    this.offlineFallback = false;
    // 会话结束清空分段音频缓存
    this.resetSegmentBuffers();
  }

  currentBackend(): AsrBackend {
    return this.backend;
  }
}

export const speechAdapter: SpeechAdapter = SpeechAdapter.getInstance();
