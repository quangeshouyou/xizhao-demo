// Core Speech Kit 端侧识别引擎封装：作为豆包未配置/断网/失败时的离线底座。
// 适配 SDK 真实约束：
// - 仅 zh-CN、仅离线（online=1）；
// - writeAudio 单次只接受 640/1280 字节（按 1280 字节 / 40ms 队列节奏写入，不丢帧）；
// - 单会话累计音频上限 60000ms：45s 静音边界软轮换、55s 硬切，轮换时等待 finish/onComplete；
// - 轮换保留 250ms 音频重叠，新会话首句做最长公共前缀/后缀去重；
// - 时间按样本计数单调递增，句子 ID 稳定为 <meetingId>:<captureId>:<seq>；
// - SDK 不提供 confidence 时不填（undefined），不伪造固定值。
import { speechRecognizer } from '@kit.CoreSpeechKit';
import { BusinessError } from '@kit.BasicServicesKit';
import { hilog } from '@kit.PerformanceAnalysisKit';
import { RecognitionEvent, VadSegmentEvent } from '../data/Models';
import {
  PcmChunker, CaptureClock, mapCoreError, CoreErrorAction, makeUtteranceId,
  sanitizeSessionId, sessionMsFromBytes, shouldSoftRotate, shouldHardRotate,
  trimOverlapText, trimOverlapAudio, OVERLAP_BYTES, CHUNK_INTERVAL_MS,
  SOFT_ROTATE_MS, HARD_ROTATE_MS
} from './CoreAsrLogic';

const TAG: string = 'XZASR';
const LOG_DOMAIN: number = 0xD000;
/** 等待 finish/onComplete 的尾句超时（轮换/停止） */
const COMPLETE_WAIT_MS: number = 2500;
/** 等待 startListening 异步 onStart 的兜底时长（等待期间音频排队，不丢帧） */
const START_WAIT_MS: number = 300;
/** 轮换/重建期间暂存音频上限（15s），防异常情况下内存膨胀 */
const MAX_DEFERRED_BYTES: number = 16000 * 2 * 15;

export class CoreAsrCallbacks {
  onPartial: (text: string) => void;
  onFinal: (event: RecognitionEvent) => void;
  onVad: (event: VadSegmentEvent) => void;
  onError: (code: number, message: string) => void;
  /** 引擎重建时通知上层轮换 capture_id（可选） */
  onRebuild: (reason: string) => void;

  constructor(onPartial: (text: string) => void, onFinal: (event: RecognitionEvent) => void,
    onVad: (event: VadSegmentEvent) => void, onError: (code: number, message: string) => void,
    onRebuild: (reason: string) => void = (_reason: string): void => {}) {
    this.onPartial = onPartial;
    this.onFinal = onFinal;
    this.onVad = onVad;
    this.onError = onError;
    this.onRebuild = onRebuild;
  }
}

export interface CoreProbeResult {
  canUse: boolean;
  engineCreated: boolean;
  ready: boolean;
  supportsZhOffline: boolean;
  languages: string[];
  error: string;
}

export class CoreSpeechEngine {
  private engine: speechRecognizer.SpeechRecognitionEngine | null = null;
  private ready: boolean = false;
  private callbacks: CoreAsrCallbacks | null = null;
  private hotWords: string[] = [];
  private lastErrorText: string = '';
  private lastStartErrorCode: number = 0;
  private lastStartErrorMessage: string = '';
  /** 每次创建/释放引擎递增，旧监听器回调全部失效 */
  private generation: number = 0;

  // 捕获与会话元数据
  private meetingId: string = '';
  private captureId: string = '';
  private readonly engineName: string = 'core_speech_kit';
  private baseSessionId: string = '';
  private sessionId: string = '';
  private sessionIndex: number = 0;
  private sessionActive: boolean = false;
  private sessionElapsedBytes: number = 0;
  private captureActive: boolean = false;
  private stopping: boolean = false;
  private rebuilding: boolean = false;

  // 时间/序号/文本
  private clock: CaptureClock = new CaptureClock();
  private captureBaseMs: number = 0;
  private seq: number = 0;
  private lastEmittedStartMs: number = 0;
  private lastEmittedEndMs: number = 0;
  private speechStartMs: number = -1;
  private prevTailText: string = '';
  private lastFinalRawInSession: string = '';
  private firstFinalPending: boolean = false;

  // 写入队列
  private chunker: PcmChunker = new PcmChunker();
  private writeQueue: Uint8Array[] = [];
  private writeTimer: number = -1;
  private startWaitTimer: number = -1;
  private awaitingStart: boolean = false;

  // 轮换/重建缓冲
  private overlap: Uint8Array = new Uint8Array(0);
  private deferred: Uint8Array[] = [];
  private rotating: boolean = false;
  private rotationSeq: number = 0;
  private autoRebuildUsed: boolean = false;

  // finish/onComplete 等待
  private waitCompleteSid: string = '';
  private waitCompleteResolve: (() => void) | null = null;
  private waitCompleteTimer: number = -1;
  private rotationDoneResolve: (() => void) | null = null;

  /** 能力查询：SystemCapability.AI.SpeechRecognizer */
  static canUseCoreSpeech(): boolean {
    try {
      return canIUse('SystemCapability.AI.SpeechRecognizer');
    } catch (e) {
      return false;
    }
  }

  /** 准备端侧引擎；返回是否就绪（不支持/初始化失败时返回 false，由上层决定降级与上报） */
  async prepare(callbacks: CoreAsrCallbacks, hotWords: string[] = []): Promise<boolean> {
    this.callbacks = callbacks;
    this.hotWords = hotWords.slice(0, 200);
    if (this.engine !== null && this.ready) {
      return true;
    }
    return await this.createEngineAndBind();
  }

  private async createEngineAndBind(): Promise<boolean> {
    const canUse: boolean = CoreSpeechEngine.canUseCoreSpeech();
    hilog.info(LOG_DOMAIN, TAG, 'prepare begin canUse=%{public}s', canUse ? 'true' : 'false');
    if (!canUse) {
      this.lastErrorText = '设备不支持 SystemCapability.AI.SpeechRecognizer';
      hilog.error(LOG_DOMAIN, TAG, 'prepare failed: %{public}s', this.lastErrorText);
      return false;
    }
    try {
      // 若存在上次失败遗留的引擎实例，先释放再重建，避免监听器/资源泄漏
      if (this.engine !== null) {
        try {
          this.engine.shutdown();
        } catch (e) {
          hilog.warn(LOG_DOMAIN, TAG, 'stale engine shutdown warn %{public}s', `${e}`);
        }
        this.engine = null;
        this.ready = false;
      }
      // Core Speech Kit 的 online 参数：1 = 端侧离线（仅离线可用）；recognizerMode=long 适配长语音。
      const extra: Record<string, Object> = {
        'locate': 'CN',
        'recognizerMode': 'long'
      };
      if (this.hotWords.length > 0) {
        extra['sysGeneralLexicon'] = this.hotWords.slice(0, 200);
      }
      const engineParams: speechRecognizer.CreateEngineParams = {
        language: 'zh-CN',
        online: 1,
        extraParams: extra
      };
      const created: speechRecognizer.SpeechRecognitionEngine = await speechRecognizer.createEngine(engineParams);
      this.generation++;
      this.bindListener(created, this.generation);
      this.engine = created;
      this.ready = true;
      this.lastErrorText = '';
      hilog.info(LOG_DOMAIN, TAG, 'prepare ok lang=zh-CN online=1 mode=long hot=%{public}d', this.hotWords.length);
      return true;
    } catch (e) {
      const err = e as BusinessError;
      this.engine = null;
      this.ready = false;
      const code: Object = err.code !== undefined ? err.code : '';
      const message: Object = err.message !== undefined ? err.message : '';
      this.lastErrorText = `${code} ${message}`.trim();
      hilog.error(LOG_DOMAIN, TAG, 'prepare failed code=%{public}s msg=%{public}s', `${code}`, `${message}`);
      return false;
    }
  }

  private bindListener(engine: speechRecognizer.SpeechRecognitionEngine, gen: number): void {
    const self = this;
    const listener: speechRecognizer.RecognitionListener = {
      onStart: (sessionId: string, eventMessage: string): void => {
        if (gen !== self.generation) {
          return;
        }
        hilog.info(LOG_DOMAIN, TAG, 'onStart %{public}s %{public}s', sessionId, eventMessage);
        if (sessionId === self.sessionId) {
          self.awaitingStart = false;
          self.clearStartWaitTimer();
          self.scheduleWrite(0);
        }
      },
      onEvent: (sessionId: string, eventCode: number, eventMessage: string): void => {
        if (gen !== self.generation) {
          return;
        }
        if (sessionId !== self.sessionId) {
          return;
        }
        hilog.info(LOG_DOMAIN, TAG, 'onEvent %{public}d %{public}s', eventCode, eventMessage);
        // SDK 文档：1 = 语音开始，3 = 语音结束（VAD 静音边界）
        if (eventCode === 1) {
          const nowMs: number = self.captureBaseMs + self.clock.ms();
          self.speechStartMs = nowMs >= self.lastEmittedStartMs ? nowMs : self.lastEmittedStartMs;
          self.lastFinalRawInSession = '';
        } else if (eventCode === 3) {
          self.onSilenceBoundary('sdk_event');
        }
      },
      onResult: (sessionId: string, result: speechRecognizer.SpeechRecognitionResult): void => {
        if (gen !== self.generation) {
          return;
        }
        self.handleResult(sessionId, result);
      },
      onComplete: (sessionId: string, eventMessage: string): void => {
        if (gen !== self.generation) {
          return;
        }
        hilog.info(LOG_DOMAIN, TAG, 'onComplete %{public}s %{public}s', sessionId, eventMessage);
        if (self.waitCompleteSid.length > 0 && sessionId === self.waitCompleteSid) {
          self.resolveWaitComplete();
          return;
        }
        if (sessionId === self.sessionId && !self.rotating && !self.stopping && self.captureActive) {
          // SDK 自行结束会话（例如到 60s 上限）→ 主动轮换继续，避免丢后续音频
          self.beginRotation('sdk_complete');
        }
      },
      onError: (sessionId: string, errorCode: number, errorMessage: string): void => {
        if (gen !== self.generation) {
          return;
        }
        hilog.error(LOG_DOMAIN, TAG, 'onError sid=%{public}s code=%{public}d msg=%{public}s',
          sessionId, errorCode, errorMessage);
        self.handleSdkError(sessionId, errorCode, errorMessage, 'listener');
      }
    };
    engine.setListener(listener);
  }

  /** 探针：查询真实能力（canIUse / 引擎创建 / 离线 zh-CN 语言列表） */
  async probeDetail(): Promise<CoreProbeResult> {
    const res: CoreProbeResult = {
      canUse: CoreSpeechEngine.canUseCoreSpeech(),
      engineCreated: this.engine !== null && this.ready,
      ready: this.isReady(),
      supportsZhOffline: false,
      languages: [],
      error: ''
    };
    if (!res.canUse) {
      res.error = '设备不支持 SystemCapability.AI.SpeechRecognizer';
      return res;
    }
    if (this.engine === null || !this.ready) {
      res.error = this.lastErrorText.length > 0 ? this.lastErrorText : '端侧引擎未创建';
      return res;
    }
    try {
      const query: speechRecognizer.LanguageQuery = {
        sessionId: `probe_${Date.now().toString(36)}`,
        extraParams: { 'online': 1 }
      };
      const langs: string[] = await this.engine.listLanguages(query);
      res.languages = langs;
      res.supportsZhOffline = langs.indexOf('zh-CN') >= 0;
    } catch (e) {
      const err = e as BusinessError;
      res.error = `listLanguages 失败 ${err.code ?? ''} ${err.message ?? ''}`.trim();
    }
    return res;
  }

  /** 最近一次准备失败原因（设置页/错误提示用） */
  lastError(): string {
    return this.lastErrorText;
  }

  isReady(): boolean {
    return this.ready && this.engine !== null;
  }

  currentCaptureId(): string {
    return this.captureId;
  }

  /** 更新捕获元数据（上层后端切换/重建生成新 capture_id 时调用） */
  setMetadata(meetingId: string, captureId: string): void {
    if (this.captureId !== captureId) {
      this.seq = 0;
    }
    this.meetingId = meetingId;
    this.captureId = captureId;
  }

  /** 启动一次新捕获：旧会话必须先停止（stop() 已等待 onComplete） */
  async start(meetingId: string, captureId: string): Promise<void> {
    if (this.engine === null || !this.ready) {
      throw new Error('端侧语音识别引擎未就绪');
    }
    if (this.sessionActive || this.rotating || this.rebuilding) {
      await this.stop();
    }
    this.meetingId = meetingId;
    this.captureId = captureId;
    this.seq = 0;
    this.clock.reset();
    this.captureBaseMs = Date.now();
    this.lastEmittedStartMs = this.captureBaseMs;
    this.lastEmittedEndMs = this.captureBaseMs;
    this.speechStartMs = -1;
    this.prevTailText = '';
    this.lastFinalRawInSession = '';
    this.firstFinalPending = false;
    this.overlap = new Uint8Array(0);
    this.deferred = [];
    this.writeQueue = [];
    this.chunker.reset();
    this.sessionElapsedBytes = 0;
    this.sessionIndex = 0;
    this.rotationSeq++;
    this.rotating = false;
    this.rebuilding = false;
    this.stopping = false;
    this.autoRebuildUsed = false;
    this.captureActive = true;
    this.waitCompleteSid = '';
    this.baseSessionId = `${sanitizeSessionId(captureId)}-${Date.now().toString(36)}`;
    const sid: string = `${this.baseSessionId}-s${this.sessionIndex}`;
    this.sessionIndex++;
    const errText: string = this.startListeningRaw(sid);
    if (errText.length > 0) {
      this.captureActive = false;
      this.sessionActive = false;
      this.sessionId = '';
      throw new Error(`端侧语音识别启动失败（${this.lastStartErrorCode} ${this.lastStartErrorMessage}）`);
    }
    hilog.info(LOG_DOMAIN, TAG, 'start capture=%{public}s session=%{public}s', captureId, sid);
  }

  /** 仅调用 SDK startListening，失败不触发重建（由调用方决定） */
  private startListeningRaw(sid: string): string {
    if (this.engine === null) {
      this.lastStartErrorCode = 1002200007;
      this.lastStartErrorMessage = '引擎未初始化';
      return '1002200007 引擎未初始化';
    }
    try {
      const params: speechRecognizer.StartParams = {
        sessionId: sid,
        audioInfo: {
          audioType: 'pcm', sampleRate: 16000, soundChannel: 1, sampleBit: 16
        },
        extraParams: { 'online': 1 }
      };
      this.engine.startListening(params);
      this.sessionId = sid;
      this.sessionActive = true;
      this.sessionElapsedBytes = 0;
      this.firstFinalPending = this.prevTailText.length > 0;
      this.lastFinalRawInSession = '';
      this.speechStartMs = -1;
      this.awaitingStart = true;
      this.armStartWait();
      return '';
    } catch (e) {
      const err = e as BusinessError;
      const code: number = err.code !== undefined ? err.code : 0;
      const message: string = err.message !== undefined ? err.message : `${e}`;
      this.lastStartErrorCode = code;
      this.lastStartErrorMessage = message;
      this.lastErrorText = `${code} ${message}`.trim();
      hilog.error(LOG_DOMAIN, TAG, 'startListening failed code=%{public}d msg=%{public}s', code, message);
      return `${code} ${message}`;
    }
  }

  private armStartWait(): void {
    this.clearStartWaitTimer();
    const self = this;
    this.startWaitTimer = setTimeout((): void => {
      self.startWaitTimer = -1;
      if (self.awaitingStart) {
        // 某些版本 onStart 回调慢/缺失：兜底放行队列（音频仍按 40ms 节拍写入）
        self.awaitingStart = false;
        self.scheduleWrite(0);
      }
    }, START_WAIT_MS);
  }

  private clearStartWaitTimer(): void {
    if (this.startWaitTimer >= 0) {
      clearTimeout(this.startWaitTimer);
      this.startWaitTimer = -1;
    }
  }

  /** 写入 16k/16bit/单声道 PCM：内部切片为 1280 字节并按 40ms 节拍队列写入 */
  writeAudio(pcm: ArrayBuffer): void {
    if (!this.captureActive || this.stopping || pcm.byteLength < 2) {
      return;
    }
    const bytes: Uint8Array = new Uint8Array(pcm);
    this.clock.addBytes(bytes.length);
    this.updateOverlap(bytes);
    if (!this.sessionActive || this.rotating || this.rebuilding) {
      // 初始化/轮换/重建期间：缓存原始音频，新会话就绪后按顺序送入
      this.pushDeferred(bytes.slice());
      return;
    }
    // 当前会话已接近 55s 硬上限：当前帧归入新会话，立即轮换
    if (shouldHardRotate(sessionMsFromBytes(this.sessionElapsedBytes))) {
      this.absorbPendingAudio();
      this.pushDeferred(bytes.slice());
      this.beginRotation('hard');
      return;
    }
    const chunks: Uint8Array[] = this.chunker.push(bytes);
    for (const c of chunks) {
      this.writeQueue.push(c);
    }
    if (this.writeQueue.length > 0) {
      this.scheduleWrite(CHUNK_INTERVAL_MS);
    }
  }

  private updateOverlap(bytes: Uint8Array): void {
    if (bytes.length >= OVERLAP_BYTES) {
      this.overlap = bytes.slice(bytes.length - OVERLAP_BYTES);
      return;
    }
    const merged: Uint8Array = new Uint8Array(this.overlap.length + bytes.length);
    merged.set(this.overlap, 0);
    merged.set(bytes, this.overlap.length);
    this.overlap = trimOverlapAudio(merged);
  }

  private deferredBytes(): number {
    let total: number = 0;
    for (const d of this.deferred) {
      total += d.length;
    }
    return total;
  }

  private pushDeferred(bytes: Uint8Array): void {
    if (this.deferredBytes() + bytes.length > MAX_DEFERRED_BYTES) {
      hilog.warn(LOG_DOMAIN, TAG, 'deferred buffer full, drop %{public}d bytes', bytes.length);
      return;
    }
    this.deferred.push(bytes);
  }

  /** 把队列里尚未写入的块移到 deferred 头部，保证顺序与不丢帧 */
  private absorbPendingAudio(): void {
    if (this.writeQueue.length === 0) {
      return;
    }
    const queued: Uint8Array[] = this.writeQueue;
    this.writeQueue = [];
    this.deferred = queued.concat(this.deferred);
  }

  private scheduleWrite(delayMs: number): void {
    if (this.writeTimer >= 0) {
      return;
    }
    if (this.writeQueue.length === 0) {
      return;
    }
    const self = this;
    this.writeTimer = setTimeout((): void => {
      self.writeTimer = -1;
      self.pumpWriteQueue();
    }, delayMs);
  }

  private stopWriteTimer(): void {
    if (this.writeTimer >= 0) {
      clearTimeout(this.writeTimer);
      this.writeTimer = -1;
    }
  }

  private pumpWriteQueue(): void {
    if (this.writeQueue.length === 0) {
      return;
    }
    if (this.rotating || this.rebuilding || !this.sessionActive || this.engine === null) {
      this.scheduleWrite(30);
      return;
    }
    if (this.awaitingStart) {
      this.scheduleWrite(20);
      return;
    }
    const chunk: Uint8Array | undefined = this.writeQueue.shift();
    if (chunk === undefined) {
      return;
    }
    this.feedChunk(chunk);
    if (this.writeQueue.length > 0 && !this.rotating && !this.stopping) {
      this.scheduleWrite(CHUNK_INTERVAL_MS);
    }
  }

  private feedChunk(chunk: Uint8Array): void {
    if (this.engine === null || !this.sessionActive || this.sessionId.length === 0) {
      this.pushDeferred(chunk);
      return;
    }
    try {
      this.engine.writeAudio(this.sessionId, chunk);
      this.sessionElapsedBytes += chunk.length;
      if (!this.stopping && shouldHardRotate(sessionMsFromBytes(this.sessionElapsedBytes))) {
        this.beginRotation('hard');
      }
    } catch (e) {
      const err = e as BusinessError;
      const code: number = err.code !== undefined ? err.code : 0;
      const message: string = err.message !== undefined ? err.message : `${e}`;
      hilog.error(LOG_DOMAIN, TAG, 'writeAudio failed code=%{public}d msg=%{public}s', code, message);
      if (this.stopping) {
        return;
      }
      // 当前块未成功写入：放回队首，由轮换/重建后的新会话继续发送
      this.writeQueue.unshift(chunk);
      this.handleSdkError(this.sessionId, code, message, 'writeAudio');
    }
  }

  /** 外部 VAD 静音边界（SpeechAdapter 的 VadSegmenter 也可通知） */
  notifySilenceBoundary(): void {
    this.onSilenceBoundary('adapter_vad');
  }

  private onSilenceBoundary(origin: string): void {
    if (this.rotating || !this.sessionActive || !this.captureActive || this.stopping) {
      return;
    }
    const sMs: number = sessionMsFromBytes(this.sessionElapsedBytes);
    if (shouldSoftRotate(sMs, true)) {
      hilog.info(LOG_DOMAIN, TAG, 'soft rotate at silence origin=%{public}s ms=%{public}d', origin, sMs);
      this.beginRotation('silence');
    }
  }

  private handleResult(sid: string, result: speechRecognizer.SpeechRecognitionResult): void {
    if (sid !== this.sessionId) {
      return;
    }
    if (this.callbacks === null) {
      return;
    }
    const text: string = result.result ?? '';
    if (!result.isFinal) {
      this.callbacks.onPartial(text);
      return;
    }
    this.emitFinal(text);
  }

  private emitFinal(rawText: string): void {
    if (this.callbacks === null) {
      return;
    }
    const raw: string = rawText.trim();
    if (raw.length === 0) {
      return;
    }
    // 同会话连续重复 final 去重
    if (raw === this.lastFinalRawInSession) {
      hilog.info(LOG_DOMAIN, TAG, 'drop duplicate final in session');
      return;
    }
    let out: string = raw;
    if (this.firstFinalPending) {
      this.firstFinalPending = false;
      if (this.prevTailText.length > 0) {
        out = trimOverlapText(this.prevTailText, raw);
        if (out.length === 0) {
          hilog.info(LOG_DOMAIN, TAG, 'drop overlap duplicate final after rotate');
          this.lastFinalRawInSession = raw;
          return;
        }
        hilog.info(LOG_DOMAIN, TAG, 'trim overlap prefix: rawLen=%{public}d outLen=%{public}d',
          raw.length, out.length);
      }
    }
    // 按样本计数维护单调时间（base + 样本毫秒）
    const nowMs: number = this.captureBaseMs + this.clock.ms();
    let endMs: number = nowMs >= this.lastEmittedEndMs ? nowMs : this.lastEmittedEndMs;
    let startMs: number = this.speechStartMs >= 0
      ? this.speechStartMs
      : Math.max(this.lastEmittedStartMs, endMs - 1000);
    if (startMs < this.lastEmittedStartMs) {
      startMs = this.lastEmittedStartMs;
    }
    if (endMs < startMs) {
      endMs = startMs;
    }
    this.speechStartMs = -1;
    this.lastEmittedStartMs = startMs;
    this.lastEmittedEndMs = endMs;
    this.prevTailText = out;
    this.lastFinalRawInSession = raw;
    this.seq++;
    const ev: RecognitionEvent = {
      utteranceId: makeUtteranceId(this.meetingId, this.captureId, this.seq),
      text: out,
      isFinal: true,
      startTimeMs: startMs,
      endTimeMs: endMs,
      language: 'zh-CN',
      captureId: this.captureId,
      engine: this.engineName
    };
    // SDK 无置信度字段：confidence 保持 undefined，不填固定值
    this.callbacks.onFinal(ev);
  }

  private waitComplete(timeoutMs: number): Promise<void> {
    return new Promise<void>((resolve: () => void): void => {
      this.waitCompleteResolve = resolve;
      if (this.waitCompleteTimer >= 0) {
        clearTimeout(this.waitCompleteTimer);
      }
      const self = this;
      this.waitCompleteTimer = setTimeout((): void => {
        self.waitCompleteTimer = -1;
        hilog.warn(LOG_DOMAIN, TAG, 'wait onComplete timeout sid=%{public}s', self.waitCompleteSid);
        self.resolveWaitComplete();
      }, timeoutMs);
    });
  }

  private resolveWaitComplete(): void {
    if (this.waitCompleteTimer >= 0) {
      clearTimeout(this.waitCompleteTimer);
      this.waitCompleteTimer = -1;
    }
    const resolve = this.waitCompleteResolve;
    this.waitCompleteResolve = null;
    this.waitCompleteSid = '';
    if (resolve !== null) {
      resolve();
    }
  }

  /** 会话轮换：结束旧会话并等待尾句 finish/onComplete，再启动新会话 */
  private beginRotation(reason: string): void {
    if (this.rotating || !this.sessionActive || this.engine === null || this.sessionId.length === 0) {
      return;
    }
    const token: number = ++this.rotationSeq;
    const oldSid: string = this.sessionId;
    this.rotating = true;
    this.sessionActive = false;
    this.awaitingStart = false;
    this.clearStartWaitTimer();
    this.stopWriteTimer();
    this.absorbPendingAudio();
    hilog.info(LOG_DOMAIN, TAG, 'begin rotation reason=%{public}s sid=%{public}s sessionMs=%{public}d',
      reason, oldSid, sessionMsFromBytes(this.sessionElapsedBytes));
    this.waitCompleteSid = oldSid;
    const wait: Promise<void> = this.waitComplete(COMPLETE_WAIT_MS);
    try {
      this.engine.finish(oldSid);
    } catch (e) {
      const err = e as BusinessError;
      hilog.error(LOG_DOMAIN, TAG, 'finish failed code=%{public}s msg=%{public}s',
        `${err.code ?? ''}`, `${err.message ?? ''}`);
      this.resolveWaitComplete();
    }
    const self = this;
    wait.then((): void => {
      if (token !== self.rotationSeq) {
        return;
      }
      self.completeRotation();
    });
  }

  private completeRotation(): void {
    this.rotating = false;
    const doneResolve = this.rotationDoneResolve;
    this.rotationDoneResolve = null;
    if (this.stopping || !this.captureActive || this.engine === null) {
      this.sessionActive = false;
      this.sessionId = '';
      if (doneResolve !== null) {
        doneResolve();
      }
      return;
    }
    this.sessionId = '';
    this.sessionActive = false;
    this.stopWriteTimer();
    this.chunker.reset();
    const q: Uint8Array[] = [];
    // 重叠尾部音频（250ms）作为新会话开头，减少切点丢字；配合首句前缀去重
    if (this.overlap.length > 0) {
      for (const c of this.chunker.push(this.overlap)) {
        q.push(c);
      }
    }
    for (const d of this.deferred) {
      for (const c of this.chunker.push(d)) {
        q.push(c);
      }
    }
    this.deferred = [];
    this.writeQueue = q;
    const newSid: string = `${this.baseSessionId}-s${this.sessionIndex}`;
    this.sessionIndex++;
    this.firstFinalPending = this.prevTailText.length > 0;
    const errText: string = this.startListeningRaw(newSid);
    if (errText.length > 0) {
      const code: number = this.lastStartErrorCode;
      const msg: string = this.lastStartErrorMessage;
      this.sessionId = '';
      if (doneResolve !== null) {
        doneResolve();
      }
      this.handleSdkError(newSid, code, msg, 'startListeningAfterRotate');
      return;
    }
    hilog.info(LOG_DOMAIN, TAG, 'rotation complete newSid=%{public}s overlapBytes=%{public}d',
      newSid, this.overlap.length);
    this.scheduleWrite(0);
    if (doneResolve !== null) {
      doneResolve();
    }
  }

  private waitRotationDone(): Promise<void> {
    return new Promise<void>((resolve: () => void): void => {
      this.rotationDoneResolve = resolve;
    });
  }

  private handleSdkError(sid: string, code: number, message: string, origin: string): void {
    hilog.error(LOG_DOMAIN, TAG, 'sdk error origin=%{public}s sid=%{public}s code=%{public}d msg=%{public}s',
      origin, sid, code, message);
    // 旧会话（轮换中等待 onComplete 的会话）错误：只结束等待，不算当前会话错误
    if (sid.length > 0 && this.sessionId.length > 0 && sid !== this.sessionId) {
      if (this.waitCompleteSid.length > 0 && sid === this.waitCompleteSid) {
        this.resolveWaitComplete();
      }
      return;
    }
    if (this.waitCompleteSid.length > 0 && sid === this.waitCompleteSid) {
      this.resolveWaitComplete();
    }
    const action: CoreErrorAction = mapCoreError(code, message);
    const detail: string = `${action.message}（原始错误 ${code}${message.length > 0 ? ' ' + message : ''}）`;
    if (this.callbacks !== null) {
      this.callbacks.onError(code, detail);
    }
    if (this.stopping) {
      this.sessionActive = false;
      return;
    }
    if (action.rotate) {
      if (!this.rotating) {
        this.beginRotation(`error_${code}`);
      }
      return;
    }
    if (action.rebuild) {
      if (this.autoRebuildUsed || this.rebuilding) {
        // 重建机会已用完仍失败：标记不可用并显式上报（含原始码），由上层降级仅录音
        this.ready = false;
        this.sessionActive = false;
        this.captureActive = false;
        this.stopWriteTimer();
        this.clearStartWaitTimer();
        this.lastErrorText = `${code} ${message}`.trim();
        hilog.error(LOG_DOMAIN, TAG, 'engine unavailable after rebuild code=%{public}d', code);
        if (this.callbacks !== null) {
          this.callbacks.onError(code, `端侧引擎重建失败，识别不可用（原始错误 ${code}${message.length > 0 ? ' ' + message : ''}）`);
        }
        return;
      }
      this.autoRebuildUsed = true;
      if (this.callbacks !== null) {
        this.callbacks.onRebuild(`error_${code}`);
      }
      void this.rebuildEngine(code, message);
      return;
    }
    // 参数校验失败等：上报但不重建
  }

  /** 重建引擎一次：shutdown 旧引擎、重新 createEngine/setListener，再从重叠音频续接 */
  private async rebuildEngine(code: number, message: string): Promise<void> {
    if (this.rebuilding) {
      return;
    }
    this.rebuilding = true;
    try {
      hilog.info(LOG_DOMAIN, TAG, 'rebuild engine start code=%{public}d', code);
      this.stopWriteTimer();
      this.clearStartWaitTimer();
      this.resolveWaitComplete();
      this.rotating = false;
      this.sessionActive = false;
      this.sessionId = '';
      this.awaitingStart = false;
      this.absorbPendingAudio();
      const old: speechRecognizer.SpeechRecognitionEngine | null = this.engine;
      this.generation++;
      this.engine = null;
      this.ready = false;
      if (old !== null) {
        try {
          old.shutdown();
        } catch (e) {
          hilog.error(LOG_DOMAIN, TAG, 'old engine shutdown error %{public}s', `${e}`);
        }
      }
      const ok: boolean = await this.createEngineAndBind();
      if (!ok) {
        this.ready = false;
        this.captureActive = false;
        this.lastErrorText = this.lastErrorText.length > 0 ? this.lastErrorText : `${code} ${message}`;
        hilog.error(LOG_DOMAIN, TAG, 'rebuild createEngine failed: %{public}s', this.lastErrorText);
        if (this.callbacks !== null) {
          this.callbacks.onError(code,
            `端侧引擎重建失败，识别不可用（原始错误 ${code}${message.length > 0 ? ' ' + message : ''}）：${this.lastErrorText}`);
        }
        return;
      }
      this.ready = true;
      this.stopWriteTimer();
      this.chunker.reset();
      const q: Uint8Array[] = [];
      if (this.overlap.length > 0) {
        for (const c of this.chunker.push(this.overlap)) {
          q.push(c);
        }
      }
      for (const d of this.deferred) {
        for (const c of this.chunker.push(d)) {
          q.push(c);
        }
      }
      this.deferred = [];
      this.writeQueue = q;
      const newSid: string = `${this.baseSessionId}-r${this.sessionIndex}`;
      this.sessionIndex++;
      this.lastFinalRawInSession = '';
      const errText: string = this.startListeningRaw(newSid);
      if (errText.length > 0) {
        this.ready = false;
        this.captureActive = false;
        this.sessionActive = false;
        this.sessionId = '';
        hilog.error(LOG_DOMAIN, TAG, 'rebuild startListening failed %{public}s', errText);
        if (this.callbacks !== null) {
          this.callbacks.onError(code,
            `端侧重建后启动失败，识别不可用（原始错误 ${code}${message.length > 0 ? ' ' + message : ''}）：${errText}`);
        }
        return;
      }
      hilog.info(LOG_DOMAIN, TAG, 'rebuild ok newSid=%{public}s', newSid);
      this.scheduleWrite(0);
    } finally {
      this.rebuilding = false;
    }
  }

  /** 停止当前捕获：冲刷队列并等待 finish/onComplete 尾句，引擎保留可复用 */
  async stop(): Promise<void> {
    if (!this.captureActive && !this.sessionActive && !this.rotating && this.writeQueue.length === 0) {
      return;
    }
    this.stopping = true;
    this.clearStartWaitTimer();
    this.awaitingStart = false;
    if (this.rotating) {
      const done: Promise<void> = this.waitRotationDone();
      await done;
    }
    if (this.engine === null || this.sessionId.length === 0) {
      this.finishStop();
      return;
    }
    this.stopWriteTimer();
    // 冲刷 chunker 尾部与所有待写块（按序写入，避免尾句丢字）
    const tail: Uint8Array[] = this.chunker.flush();
    for (const c of tail) {
      this.writeQueue.push(c);
    }
    while (this.writeQueue.length > 0) {
      const chunk: Uint8Array | undefined = this.writeQueue.shift();
      if (chunk === undefined) {
        break;
      }
      this.feedChunk(chunk);
    }
    if (this.sessionActive && this.sessionId.length > 0) {
      const sid: string = this.sessionId;
      this.sessionActive = false;
      this.waitCompleteSid = sid;
      const wait: Promise<void> = this.waitComplete(COMPLETE_WAIT_MS);
      try {
        this.engine.finish(sid);
      } catch (e) {
        const err = e as BusinessError;
        hilog.error(LOG_DOMAIN, TAG, 'stop finish failed code=%{public}s msg=%{public}s',
          `${err.code ?? ''}`, `${err.message ?? ''}`);
        this.resolveWaitComplete();
      }
      await wait;
    }
    this.finishStop();
  }

  private finishStop(): void {
    this.stopWriteTimer();
    this.clearStartWaitTimer();
    this.resolveWaitComplete();
    this.sessionActive = false;
    this.rotating = false;
    this.rotationSeq++;
    this.sessionId = '';
    this.writeQueue = [];
    this.deferred = [];
    this.overlap = new Uint8Array(0);
    this.chunker.reset();
    this.sessionElapsedBytes = 0;
    this.awaitingStart = false;
    this.captureActive = false;
    this.stopping = false;
    this.rotationDoneResolve = null;
  }

  /** 完整释放：清理定时器、注销监听器（置空实现）、shutdown 引擎 */
  release(): void {
    this.stopWriteTimer();
    this.clearStartWaitTimer();
    this.resolveWaitComplete();
    this.rotationSeq++;
    this.generation++;
    const old: speechRecognizer.SpeechRecognitionEngine | null = this.engine;
    const activeSid: string = this.sessionId;
    this.engine = null;
    this.ready = false;
    this.sessionActive = false;
    this.captureActive = false;
    this.rotating = false;
    this.sessionId = '';
    this.writeQueue = [];
    this.deferred = [];
    this.overlap = new Uint8Array(0);
    this.chunker.reset();
    this.callbacks = null;
    this.lastErrorText = '';
    if (old !== null) {
      try {
        if (activeSid.length > 0) {
          old.cancel(activeSid);
        }
      } catch (e) {
        hilog.warn(LOG_DOMAIN, TAG, 'release cancel error %{public}s', `${e}`);
      }
      try {
        const noop: speechRecognizer.RecognitionListener = {
          onStart: (_sid: string, _msg: string): void => {},
          onEvent: (_sid: string, _code: number, _msg: string): void => {},
          onResult: (_sid: string, _res: speechRecognizer.SpeechRecognitionResult): void => {},
          onComplete: (_sid: string, _msg: string): void => {},
          onError: (_sid: string, _code: number, _msg: string): void => {}
        };
        old.setListener(noop);
      } catch (e) {
        hilog.warn(LOG_DOMAIN, TAG, 'release unbind listener error %{public}s', `${e}`);
      }
      try {
        old.shutdown();
      } catch (e) {
        hilog.warn(LOG_DOMAIN, TAG, 'release shutdown error %{public}s', `${e}`);
      }
    }
    hilog.info(LOG_DOMAIN, TAG, 'released');
  }
}

/** 导出阈值常量供 SpeechAdapter/测试引用 */
export const CORE_SOFT_ROTATE_MS: number = SOFT_ROTATE_MS;
export const CORE_HARD_ROTATE_MS: number = HARD_ROTATE_MS;
