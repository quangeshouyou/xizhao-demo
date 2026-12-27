// 闻简 · 豆包 Seeduplex 3.0 全双工实时语音客户端（ArkTS）
// 协议对齐桌面 c_app/duplex_call.c：
//   wss://openspeech.bytedance.com/api/v3/duplex/realtime/dialogue
//   握手头：X-Api-Key: <豆包 API Key>（与桌面端一致，不发送 App-Id）
//   文本帧 JSON：session.create（model 1.2.6.0 / 16k PCM 入 / 24k PCM 出 / jupiter 音色）→ 等 session.created
//   上行：input_audio_buffer.append{audio:base64(16k/16bit/mono PCM)}，本地 600ms 静音判停后 input_audio_buffer.commit；
//        文本播报：speech_text_buffer.commit{text}（服务端自动以实时语音回复，非 TTS）
//   下行：response.output_audio.delta（base64 → 24k PCM 流式写入 AudioRenderer）、
//        response.audio_transcript/output_text（模型字幕）、input_audio_transcription（用户字幕）等。
// 麦克风复用 MicCapturer（16k/单声道/16bit PCM）；下行用 AudioRenderer 24k 流式播放；全链路不使用 textToSpeech / TTS。

import { webSocket } from '@kit.NetworkKit';
import { audio } from '@kit.AudioKit';
import { BusinessError } from '@kit.BasicServicesKit';
import { util } from '@kit.ArkTS';
import { ApiConfig, ApiConfigSnapshot } from '../adapters/ApiConfig';
import { micCapturer } from './MicCapturer';

/** 事件类型：status 状态 / user 用户字幕 / assistant 模型字幕 / error 错误 / ended 会话结束 */
export interface DuplexVoiceEvent {
  type: string;
  text: string;
  final: boolean;
}

/** 启动/提交结果：失败时 error 为中文真实错误 */
export interface DuplexStartResult {
  ok: boolean;
  error: string;
  warning: string;
}

export type DuplexEventListener = (ev: DuplexVoiceEvent) => void;

interface DuplexAudioFormat {
  type: string;
  rate: number;
}

interface DuplexAudioInput {
  format: DuplexAudioFormat;
}

interface DuplexAudioOutput {
  format: DuplexAudioFormat;
  voice: string;
}

interface DuplexAudioCfg {
  input: DuplexAudioInput;
  output: DuplexAudioOutput;
}

interface DuplexSessionCfg {
  model: string;
  instructions: string;
  audio: DuplexAudioCfg;
}

interface DuplexSessionCreate {
  type: string;
  session: DuplexSessionCfg;
}

interface DuplexTextCommit {
  type: string;
  text: string;
}

const DUPLEX_URL: string = 'wss://openspeech.bytedance.com/api/v3/duplex/realtime/dialogue';
const DUPLEX_MODEL: string = '1.2.6.0';
// Seeduplex 3.0 全双工仅支持 jupiter 系列音色
const DUPLEX_VOICE: string = 'zh_female_vv_jupiter_bigtts';
const DUPLEX_INSTRUCTIONS: string =
  '你是闻简无障碍沟通助手，用自然、耐心、清晰的中文口语帮助听障/语障人士与工作人员沟通。回答简短直接，适合实时语音播报。';
const CONNECT_TIMEOUT_MS: number = 12000;
const VAD_SILENCE_MS: number = 600;
const VAD_SPEECH_RMS: number = 0.010;
const NOISE_GATE_RMS: number = 0.004;

export class DuplexRealtimeVoice {
  private ws: webSocket.WebSocket | null = null;
  private renderer: audio.AudioRenderer | null = null;
  private active: boolean = false;
  private connecting: boolean = false;
  private created: boolean = false;
  private closed: boolean = true;
  private listener: DuplexEventListener | null = null;
  private connectResolve: ((r: DuplexStartResult) => void) | null = null;
  private connectTimer: number = -1;
  private playQueue: Uint8Array[] = [];
  private pumping: boolean = false;
  private suppressAudio: boolean = false;
  private agentSpeaking: boolean = false;
  private idleTimer: number = -1;
  private lastSpeechAt: number = 0;
  private awaiting: boolean = false;
  private speechSinceCommit: boolean = false;
  private commitAt: number = 0;
  private interruptBase: number = 0;
  private interruptMs: number = 0;

  isActive(): boolean {
    return this.active;
  }

  /** 注册事件监听（传 null 取消） */
  onEvent(cb: DuplexEventListener | null): void {
    this.listener = cb;
  }

  private emit(type: string, text: string, final: boolean): void {
    const cb: DuplexEventListener | null = this.listener;
    if (cb === null) {
      return;
    }
    try {
      cb({ type: type, text: text, final: final });
    } catch (e) {
      console.error(`[Duplex] 事件回调异常：${JSON.stringify(e)}`);
    }
  }

  private emitStatus(text: string): void {
    this.emit('status', text, false);
  }

  /** 启动全双工实时会话（豆包全双工 WS + 麦克风采集 + 24k 播放器） */
  async start(): Promise<DuplexStartResult> {
    if (this.active) {
      return { ok: true, error: '', warning: '' };
    }
    if (this.connecting) {
      return { ok: false, error: '实时语音正在启动中，请稍候', warning: '' };
    }
    const cfg: ApiConfigSnapshot = ApiConfig.getInstance().get();
    const key: string = (cfg.doubaoKey ?? '').trim();
    if (key.length === 0) {
      return {
        ok: false,
        error: '未配置豆包 API Key：请到「设置 → 豆包语音」填写 API Key 后再开启全双工实时语音',
        warning: ''
      };
    }
    this.connecting = true;
    this.closed = false;
    this.created = false;
    this.active = false;
    this.playQueue = [];
    this.pumping = false;
    this.suppressAudio = false;
    this.agentSpeaking = false;
    this.awaiting = false;
    this.speechSinceCommit = false;
    this.lastSpeechAt = 0;
    this.commitAt = 0;
    this.interruptBase = 0;
    this.interruptMs = 0;
    try {
      await this.prepareRenderer();
    } catch (e) {
      const err = e as BusinessError;
      this.connecting = false;
      this.closed = true;
      return {
        ok: false,
        error: `实时语音播放器初始化失败：${err.message ?? JSON.stringify(e)}`,
        warning: ''
      };
    }
    const conn: DuplexStartResult = await this.openSocket(key);
    if (!conn.ok) {
      this.connecting = false;
      await this.cleanupSession();
      return conn;
    }
    try {
      await micCapturer.start((buf: ArrayBuffer): void => {
        this.onMicFrame(buf);
      });
    } catch (e) {
      const err = e as Error;
      this.connecting = false;
      this.emit('error', '无法开启麦克风，实时语音已停止', true);
      await this.cleanupSession();
      return {
        ok: false,
        error: `无法开启麦克风：${err.message ?? JSON.stringify(e)}`,
        warning: ''
      };
    }
    this.active = true;
    this.connecting = false;
    this.emitStatus('实时语音中 · 直接说话即可');
    return { ok: true, error: '', warning: '' };
  }

  /** 结束会话并释放 WebSocket / 麦克风 / 播放器（可重复调用） */
  async stop(): Promise<void> {
    const wasOpen: boolean = this.created || this.active || this.ws !== null;
    this.active = false;
    this.connecting = false;
    if (this.created && this.ws !== null) {
      const closeJson: string = `{"type":"session.close","event_id":"duplex_close_${Date.now()}"}`;
      this.sendJson(closeJson);
    }
    this.closed = true;
    await this.cleanupSession();
    if (wasOpen) {
      this.emitStatus('实时语音已结束');
      this.emit('ended', '实时语音已结束', true);
    }
  }

  /** 文本送入全双工实时模型（speech_text_buffer.commit），模型直接以实时语音回复 */
  async commitText(text: string): Promise<DuplexStartResult> {
    const clean: string = text.trim();
    if (clean.length === 0) {
      return { ok: false, error: '没有可发送的文字', warning: '' };
    }
    const sock: webSocket.WebSocket | null = this.ws;
    if (!this.active || this.closed || sock === null || !this.created) {
      return { ok: false, error: '实时语音尚未启动，请先点击「开始实时语音对话」', warning: '' };
    }
    const payload: DuplexTextCommit = { type: 'speech_text_buffer.commit', text: clean };
    try {
      await sock.send(JSON.stringify(payload));
    } catch (e) {
      const err = e as BusinessError;
      return { ok: false, error: `发送文字失败：${err.message ?? JSON.stringify(e)}`, warning: '' };
    }
    this.emitStatus('正在语音回答…');
    return { ok: true, error: '', warning: '' };
  }

  /* ================= 连接与事件 ================= */

  private async prepareRenderer(): Promise<void> {
    if (this.renderer !== null) {
      return;
    }
    const streamInfo: audio.AudioStreamInfo = {
      samplingRate: audio.AudioSamplingRate.SAMPLE_RATE_24000,
      channels: audio.AudioChannel.CHANNEL_1,
      sampleFormat: audio.AudioSampleFormat.SAMPLE_FORMAT_S16LE,
      encodingType: audio.AudioEncodingType.ENCODING_TYPE_RAW
    };
    const rendererInfo: audio.AudioRendererInfo = {
      usage: audio.StreamUsage.STREAM_USAGE_MEDIA,
      rendererFlags: 0
    };
    const opts: audio.AudioRendererOptions = { streamInfo: streamInfo, rendererInfo: rendererInfo };
    const r: audio.AudioRenderer = await audio.createAudioRenderer(opts);
    try {
      await r.start();
    } catch (e) {
      // 播放器启动失败：立即释放，避免 renderer 已赋值导致后续 prepareRenderer 误判已就绪及资源泄漏
      try {
        await r.release();
      } catch (re) {
        console.error(`[Duplex] renderer release after start fail: ${JSON.stringify(re)}`);
      }
      const startErr: Error = e as Error;
      throw startErr;
    }
    this.renderer = r;
  }

  private async cleanupSession(): Promise<void> {
    this.created = false;
    this.connecting = false;
    this.active = false;
    if (this.connectTimer >= 0) {
      clearTimeout(this.connectTimer);
      this.connectTimer = -1;
    }
    if (this.idleTimer >= 0) {
      clearTimeout(this.idleTimer);
      this.idleTimer = -1;
    }
    this.connectResolve = null;
    const sock: webSocket.WebSocket | null = this.ws;
    this.ws = null;
    if (sock !== null) {
      try {
        sock.close();
      } catch (e) {
        console.error(`[Duplex] close ws: ${JSON.stringify(e)}`);
      }
    }
    try {
      await micCapturer.stop();
    } catch (e) {
      console.error(`[Duplex] mic stop: ${JSON.stringify(e)}`);
    }
    this.playQueue = [];
    this.suppressAudio = false;
    this.agentSpeaking = false;
    this.awaiting = false;
    this.speechSinceCommit = false;
    this.lastSpeechAt = 0;
    this.commitAt = 0;
    this.interruptBase = 0;
    this.interruptMs = 0;
    const r: audio.AudioRenderer | null = this.renderer;
    this.renderer = null;
    if (r !== null) {
      try {
        await r.stop();
      } catch (e) {
        console.error(`[Duplex] renderer stop: ${JSON.stringify(e)}`);
      }
      try {
        await r.release();
      } catch (e) {
        console.error(`[Duplex] renderer release: ${JSON.stringify(e)}`);
      }
    }
  }

  private openSocket(key: string): Promise<DuplexStartResult> {
    return new Promise<DuplexStartResult>((resolve: (r: DuplexStartResult) => void): void => {
      try {
        const sock: webSocket.WebSocket = webSocket.createWebSocket();
        this.ws = sock;
        let settled: boolean = false;
        const settle: (r: DuplexStartResult) => void = (r: DuplexStartResult): void => {
          if (settled) {
            return;
          }
          settled = true;
          if (this.connectTimer >= 0) {
            clearTimeout(this.connectTimer);
            this.connectTimer = -1;
          }
          this.connectResolve = null;
          resolve(r);
        };
        this.connectResolve = settle;
        this.connectTimer = setTimeout((): void => {
          this.connectTimer = -1;
          if (!this.created) {
            settle({
              ok: false,
              error: '等待豆包全双工会话建立超时，请检查网络后重试',
              warning: ''
            });
            try {
              sock.close();
            } catch (e) {
              console.error(`[Duplex] timeout close: ${JSON.stringify(e)}`);
            }
          }
        }, CONNECT_TIMEOUT_MS);
        sock.on('open', (): void => {
          if (this.ws !== sock) {
            return;
          }
          const create: DuplexSessionCreate = {
            type: 'session.create',
            session: {
              model: DUPLEX_MODEL,
              instructions: DUPLEX_INSTRUCTIONS,
              audio: {
                input: { format: { type: 'pcm', rate: 16000 } },
                output: { format: { type: 'pcm_s16le', rate: 24000 }, voice: DUPLEX_VOICE }
              }
            }
          };
          this.sendJson(JSON.stringify(create));
        });
        sock.on('message', (err: BusinessError, data: string | ArrayBuffer): void => {
          if (this.ws !== sock) {
            return;
          }
          if (data === undefined || data === null) {
            return;
          }
          if (typeof data === 'string') {
            this.handleServerMessage(data as string);
          } else {
            // 协议为文本 JSON 帧；若收到二进制帧按 UTF-8 解码尝试解析
            try {
              const txt: string = util.TextDecoder.create('utf-8')
                .decodeToString(new Uint8Array(data as ArrayBuffer));
              this.handleServerMessage(txt);
            } catch (e) {
              console.warn('[Duplex] 二进制消息解码失败，已忽略');
            }
          }
        });
        sock.on('error', (err: BusinessError): void => {
          if (this.ws !== sock) {
            return;
          }
          const code: number = err.code ?? -1;
          const detail: string = err.message ?? '';
          console.error(`[Duplex] ws error ${code} ${detail}`);
          if (!this.created) {
            settle({
              ok: false,
              error: this.describeConnectError(code, detail),
              warning: ''
            });
          } else {
            this.emit('error', `实时语音连接错误（${code}）${detail.length > 0 ? '：' + detail : ''}`, true);
          }
        });
        sock.on('close', (): void => {
          if (this.ws !== sock) {
            return;
          }
          if (!this.created) {
            settle({
              ok: false,
              error: '实时语音连接在会话建立前被关闭：请检查豆包 API Key、网络及全双工权限',
              warning: ''
            });
          } else if (!this.closed) {
            this.emit('error', '实时语音连接已断开', true);
            this.emit('ended', '实时语音已结束', true);
            this.stop();
          }
        });
        const header: Record<string, string> = { 'X-Api-Key': key };
        sock.connect(DUPLEX_URL, { header: header }).catch((e: BusinessError): void => {
          if (!settled) {
            settle({
              ok: false,
              error: this.describeConnectError(e.code ?? -1, e.message ?? ''),
              warning: ''
            });
          }
        });
      } catch (e) {
        const err = e as BusinessError;
        resolve({
          ok: false,
          error: `创建实时语音连接失败：${err.message ?? JSON.stringify(e)}`,
          warning: ''
        });
      }
    });
  }

  private describeConnectError(code: number, message: string): string {
    const m: string = message ?? '';
    const lower: string = m.toLowerCase();
    if (code === 401 || code === 403 || lower.indexOf('401') >= 0 || lower.indexOf('403') >= 0 ||
      lower.indexOf('unauthorized') >= 0 || lower.indexOf('forbidden') >= 0) {
      return `豆包全双工鉴权失败（${code}）：请检查「设置 → 豆包语音」中的 API Key 是否具备全双工实时对话权限`;
    }
    const detail: string = m.length > 0 ? `：${m}` : '';
    return `豆包全双工连接失败（${code}）${detail}`;
  }

  private sendJson(json: string): void {
    const sock: webSocket.WebSocket | null = this.ws;
    if (sock === null || this.closed) {
      return;
    }
    try {
      sock.send(json).catch((e: BusinessError): void => {
        console.error(`[Duplex] 发送失败：${e.code ?? -1} ${e.message ?? ''}`);
      });
    } catch (e) {
      console.error(`[Duplex] 发送异常：${JSON.stringify(e)}`);
    }
  }

  private static asStr(v: Object | undefined): string {
    if (v === undefined || v === null) {
      return '';
    }
    if (typeof v === 'string') {
      return v as string;
    }
    return '';
  }

  private static typeIsFinal(type: string): boolean {
    return type.indexOf('completed') >= 0 || type.indexOf('done') >= 0 || type.indexOf('final') >= 0;
  }

  /** 在对象/数组中按候选字段名找首个非空字符串（兼容字段位置不固定的服务端事件） */
  private static findStr(node: Object | null | undefined, names: string[], depth: number): string {
    if (node === null || node === undefined || depth < 0) {
      return '';
    }
    if (typeof node === 'string') {
      return '';
    }
    try {
      if (Array.isArray(node)) {
        const arr: Object[] = node as Object[];
        for (let i: number = 0; i < arr.length; i++) {
          const r: string = DuplexRealtimeVoice.findStr(arr[i], names, depth - 1);
          if (r.length > 0) {
            return r;
          }
        }
        return '';
      }
      const rec: Record<string, Object> = node as Record<string, Object>;
      for (let i: number = 0; i < names.length; i++) {
        const v: Object | undefined = rec[names[i]];
        if (typeof v === 'string') {
          const s: string = v as string;
          if (s.length > 0) {
            return s;
          }
        }
      }
      const keys: string[] = Object.keys(rec);
      for (let i: number = 0; i < keys.length; i++) {
        const v: Object | undefined = rec[keys[i]];
        if (v !== null && v !== undefined && typeof v !== 'string') {
          const r: string = DuplexRealtimeVoice.findStr(v, names, depth - 1);
          if (r.length > 0) {
            return r;
          }
        }
      }
    } catch (e) {
      return '';
    }
    return '';
  }

  private static extractError(obj: Record<string, Object>): string {
    const e: Object | undefined = obj['error'];
    if (e !== undefined && e !== null && typeof e !== 'string') {
      const er: Record<string, Object> = e as Record<string, Object>;
      const code: string = DuplexRealtimeVoice.asStr(er['code']);
      const msg: string = DuplexRealtimeVoice.asStr(er['message']);
      if (msg.length > 0 && code.length > 0) {
        return `${msg}（code=${code}）`;
      }
      if (msg.length > 0) {
        return msg;
      }
      if (code.length > 0) {
        return `code=${code}`;
      }
      const t: string = DuplexRealtimeVoice.asStr(er['type']);
      if (t.length > 0) {
        return t;
      }
    }
    const code2: string = DuplexRealtimeVoice.asStr(obj['code']);
    const msg2: string = DuplexRealtimeVoice.asStr(obj['message']);
    if (msg2.length > 0 && code2.length > 0) {
      return `${msg2}（code=${code2}）`;
    }
    if (msg2.length > 0) {
      return msg2;
    }
    if (code2.length > 0) {
      return `code=${code2}`;
    }
    return '服务端返回错误但未提供详情';
  }

  private handleSessionCreated(): void {
    if (this.created) {
      return;
    }
    this.created = true;
    if (this.connectTimer >= 0) {
      clearTimeout(this.connectTimer);
      this.connectTimer = -1;
    }
    const settle: ((r: DuplexStartResult) => void) | null = this.connectResolve;
    this.connectResolve = null;
    if (settle !== null) {
      settle({ ok: true, error: '', warning: '' });
    }
    this.emitStatus('会话已建立，正在聆听…');
  }

  private handleServerMessage(msg: string): void {
    let obj: Record<string, Object>;
    try {
      obj = JSON.parse(msg) as Record<string, Object>;
    } catch (e) {
      console.warn('[Duplex] 收到非 JSON 消息，已忽略');
      return;
    }
    const type: string = DuplexRealtimeVoice.asStr(obj['type']);
    if (type.length === 0) {
      return;
    }
    if (type === 'session.created') {
      this.handleSessionCreated();
      return;
    }
    if (type === 'error' || type.indexOf('session.failed') >= 0) {
      const em: string = DuplexRealtimeVoice.extractError(obj);
      const full: string = `实时语音错误：${em}`;
      if (!this.created) {
        const settle: ((r: DuplexStartResult) => void) | null = this.connectResolve;
        this.connectResolve = null;
        if (settle !== null) {
          settle({ ok: false, error: full, warning: '' });
        }
      } else {
        this.emit('error', full, true);
        if (type.indexOf('session.failed') >= 0) {
          this.stop();
        }
      }
      return;
    }
    if (type.indexOf('session.closed') >= 0) {
      this.emit('ended', '实时语音会话已结束', true);
      this.stop();
      return;
    }
    if (type.indexOf('function_call_arguments') >= 0) {
      // 移动端未声明工具，忽略工具调用参数事件
      return;
    }
    if (type.indexOf('input_audio_transcription') >= 0 ||
      (type.indexOf('user') >= 0 && type.indexOf('transcript') >= 0)) {
      // 用户语音转写：partial/delta 透传，completed 置 final
      const t: string = DuplexRealtimeVoice.findStr(obj, ['transcript', 'partial_transcript', 'text', 'delta'], 4);
      const fin: boolean = DuplexRealtimeVoice.typeIsFinal(type);
      if (t.length > 0 || fin) {
        this.emit('user', t, fin);
      }
      return;
    }
    if (type.indexOf('output_audio.delta') >= 0 ||
      (type.indexOf('audio.delta') >= 0 && type.indexOf('transcript') < 0 && type.indexOf('input_audio') < 0)) {
      // 模型语音增量：base64 解码为 24k PCM 并流式播放
      this.handleAudioDelta(obj);
      return;
    }
    if (type.indexOf('output_text') >= 0 || type.indexOf('audio_transcript') >= 0 ||
      (type.indexOf('assistant') >= 0 && type.indexOf('transcript') >= 0)) {
      // 模型文本字幕：delta 透传，done/completed 置 final
      const t: string = DuplexRealtimeVoice.findStr(obj, ['transcript', 'text', 'delta'], 4);
      const fin: boolean = DuplexRealtimeVoice.typeIsFinal(type);
      if (t.length > 0 || fin) {
        this.emit('assistant', t, fin);
      }
      return;
    }
  }

  /* ================= 下行音频播放 ================= */

  private handleAudioDelta(obj: Record<string, Object>): void {
    let b: string = DuplexRealtimeVoice.asStr(obj['delta']);
    if (b.length === 0) {
      b = DuplexRealtimeVoice.asStr(obj['audio']);
    }
    if (b.length === 0) {
      b = DuplexRealtimeVoice.findStr(obj, ['delta'], 3);
    }
    if (b.length === 0) {
      return;
    }
    let pcm: Uint8Array;
    try {
      pcm = new util.Base64Helper().decodeSync(b);
    } catch (e) {
      console.error(`[Duplex] 音频解码失败：${JSON.stringify(e)}`);
      return;
    }
    if (pcm.length < 2) {
      return;
    }
    // 服务端分片可能解出奇数字节：丢弃末尾 1 字节，避免 16bit 样本错位
    const usable: number = pcm.length - (pcm.length % 2);
    if (usable <= 0) {
      return;
    }
    const chunk: Uint8Array = usable === pcm.length ? pcm : pcm.slice(0, usable);
    this.enqueueAudio(chunk);
  }

  private enqueueAudio(pcm: Uint8Array): void {
    if (pcm.length === 0 || this.suppressAudio || this.closed) {
      return;
    }
    if (this.playQueue.length > 200) {
      this.playQueue.shift();
    }
    this.playQueue.push(pcm);
    this.agentSpeaking = true;
    this.awaiting = false;
    if (this.idleTimer >= 0) {
      clearTimeout(this.idleTimer);
    }
    this.idleTimer = setTimeout((): void => {
      this.idleTimer = -1;
      this.agentSpeaking = false;
      if (this.active) {
        this.emitStatus('正在聆听…');
      }
    }, 900);
    this.pump();
  }

  private async pump(): Promise<void> {
    if (this.pumping) {
      return;
    }
    this.pumping = true;
    try {
      while (this.playQueue.length > 0 && !this.closed) {
        const chunk: Uint8Array = this.playQueue.shift() as Uint8Array;
        if (this.suppressAudio) {
          continue;
        }
        const renderer: audio.AudioRenderer | null = this.renderer;
        if (renderer === null) {
          break;
        }
        const ab: ArrayBuffer = new ArrayBuffer(chunk.length);
        new Uint8Array(ab).set(chunk);
        try {
          await renderer.write(ab);
        } catch (e) {
          console.error(`[Duplex] 播放写入失败：${JSON.stringify(e)}`);
          break;
        }
      }
    } finally {
      this.pumping = false;
    }
  }

  /* ================= 上行麦克风与本地判停 ================= */

  private sendPcm(bytes: Uint8Array): void {
    if (bytes.length === 0 || this.ws === null || !this.created || this.closed) {
      return;
    }
    let b64: string = '';
    try {
      b64 = new util.Base64Helper().encodeToStringSync(bytes);
    } catch (e) {
      return;
    }
    this.sendJson(`{"type":"input_audio_buffer.append","audio":"${b64}"}`);
  }

  private interruptLocal(): void {
    this.playQueue = [];
    this.suppressAudio = true;
    this.agentSpeaking = false;
    this.awaiting = false;
    this.commitAt = 0;
    this.interruptBase = 0;
    this.interruptMs = 0;
    if (this.idleTimer >= 0) {
      clearTimeout(this.idleTimer);
      this.idleTimer = -1;
    }
    this.emitStatus('已打断 · 请继续说话');
    this.sendJson('{"type":"response.cancel"}');
  }

  private onMicFrame(buf: ArrayBuffer): void {
    if (!this.active || !this.created || this.closed) {
      return;
    }
    const n: number = Math.floor(buf.byteLength / 2);
    if (n <= 0) {
      return;
    }
    const pcm16: Int16Array = new Int16Array(buf, 0, n);
    let sum: number = 0;
    for (let i: number = 0; i < n; i++) {
      const v: number = pcm16[i] / 32768;
      sum += v * v;
    }
    const rawRms: number = Math.sqrt(sum / Math.max(1, n));
    const now: number = Date.now();
    const frameMs: number = n / 16000 * 1000;

    // 判停后 30 秒未收到回复时重置，避免等待状态卡死
    if (this.awaiting && this.commitAt > 0 && now - this.commitAt > 30000) {
      this.awaiting = false;
      this.commitAt = 0;
    }

    if (this.agentSpeaking) {
      // 本地打断（barge-in）：助手播报时检测到持续明显高于回声基线的人声 → 停播并取消当前回复
      if (this.interruptBase <= 0) {
        this.interruptBase = rawRms;
        this.interruptMs = 0;
      } else if (rawRms > this.interruptBase * 4.0 && rawRms > 0.05) {
        this.interruptMs += frameMs;
        if (this.interruptMs >= 600) {
          this.interruptLocal();
        }
      } else {
        this.interruptMs = 0;
        this.interruptBase = this.interruptBase * 0.9 + rawRms * 0.1;
      }
      // 助手播报期间向上游发送静音，防止喇叭回声触发服务端判停
      this.sendPcm(new Uint8Array(n * 2));
      return;
    }
    this.interruptBase = 0;
    this.interruptMs = 0;

    // 噪声门：低于阈值视为静音，其余原样上行
    const sendBuf: Uint8Array = new Uint8Array(n * 2);
    const outView: Int16Array = new Int16Array(sendBuf.buffer);
    if (rawRms >= NOISE_GATE_RMS) {
      for (let i: number = 0; i < n; i++) {
        const v: number = pcm16[i] / 32768;
        outView[i] = Math.abs(v) < NOISE_GATE_RMS ? 0 : pcm16[i];
      }
    }
    this.sendPcm(sendBuf);

    if (rawRms > VAD_SPEECH_RMS) {
      this.lastSpeechAt = now;
      this.speechSinceCommit = true;
      this.awaiting = false;
    } else if (!this.awaiting && this.speechSinceCommit && this.lastSpeechAt > 0 &&
      now - this.lastSpeechAt > VAD_SILENCE_MS) {
      // 本地判停：静音 600ms 后主动提交本轮音频，让豆包立即回复
      this.awaiting = true;
      this.speechSinceCommit = false;
      this.lastSpeechAt = 0;
      this.commitAt = now;
      this.suppressAudio = false;
      this.emitStatus('正在回答…');
      this.sendJson('{"type":"input_audio_buffer.commit"}');
    }
  }
}

// 全局单例：无障碍沟通页直接复用
export const duplexRealtimeVoice: DuplexRealtimeVoice = new DuplexRealtimeVoice();
