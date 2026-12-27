// 豆包（火山引擎）外部服务适配层：
//   - ASR：v3 流式语音识别 WebSocket 二进制协议（真实 4 字节头 + 4 字节长度 + 裸 PCM 音频帧 + 分帧响应解析）
//   - TTS：v1 HTTP 合成，base64 音频真实解码并落盘
// 认证：X-Api-App-Id / X-Api-Access-Key / X-Api-Resource-Id / X-Api-Connect-Id（火山 v3 规范）
// 不压缩（compression=0）以避免依赖非必选 gzip 能力，协议合法且更稳。

import { webSocket } from '@kit.NetworkKit';
import { http } from '@kit.NetworkKit';
import { BusinessError } from '@kit.BasicServicesKit';
import { util } from '@kit.ArkTS';
import { ApiConfig } from './ApiConfig';
import { RecognitionEvent } from '../data/Models';
import { FileUtil } from '../common/FileUtil';

interface AsrHeader {
  'X-Api-App-Key'?: string;
  'X-Api-Key'?: string;
  'X-Api-Access-Key'?: string;
  'X-Api-Resource-Id': string;
  'X-Api-Connect-Id': string;
}

interface DbUser {
  uid: string;
}

interface DbAudio {
  format: string;
  rate: number;
  bits: number;
  channel: number;
  codec: string;
  language: string;
}

interface DbRequest {
  model_name: string;
  enable_itn: boolean;
  enable_punc: boolean;
  enable_ddc: boolean;
  show_utterances: boolean;
  result_type: string;
  end_window_size: number;
  hotwords?: string[];
}

interface DbFullRequest {
  user: DbUser;
  audio: DbAudio;
  request: DbRequest;
}

interface TtsApp {
  appid: string;
  token: string;
  cluster: string;
}

interface TtsUser {
  uid: string;
}

interface TtsAudio {
  voice_type: string;
  encoding: string;
  speed_ratio: number;
  volume_ratio: number;
  pitch_ratio: number;
}

interface TtsRequest {
  reqid: string;
  text: string;
  text_type: string;
  operation: string;
}

interface TtsBody {
  app: TtsApp;
  user: TtsUser;
  audio: TtsAudio;
  request: TtsRequest;
}

export interface DoubaoAsrConfig {
  language: string;
  hotWords: string[];
  appId: string;
  accessToken: string;
  resourceId: string;
}

export interface AsrCallbacks {
  onPartial: (text: string) => void;
  onFinal: (event: RecognitionEvent) => void;
  onError: (code: number, message: string) => void;
  onOpen: () => void;
  onClose: () => void;
}

const MSG_FULL_CLIENT: number = 0x1;
const MSG_AUDIO_ONLY: number = 0x2;
const MSG_SERVER_RESP: number = 0x9;
const MSG_SERVER_ACK: number = 0xB;
const MSG_ERROR: number = 0xF;

const SER_JSON: number = 0x1;
const SER_RAW: number = 0x0;
const COMP_NONE: number = 0x0;

const FLAG_NONE: number = 0x0;
const FLAG_POS_SEQ: number = 0x1;
const FLAG_LAST_NO_SEQ: number = 0x2;

/** 豆包 v3 流式 ASR */
export class DoubaoAsrStream {
  private ws: webSocket.WebSocket | null = null;
  private config: DoubaoAsrConfig;
  private callbacks: AsrCallbacks;
  // 全量请求后服务端自动分配序列 1，音频帧从 2 开始递增
  private seq: number = 1;
  private sessionId: string = '';
  private startedAt: number = 0;
  private closed: boolean = false;
  private opened: boolean = false;
  private pending: Uint8Array[] = [];
  private static readonly MAX_PENDING_FRAMES: number = 200;
  private static readonly CONNECT_TIMEOUT_MS: number = 4000;
  // 重连退避：1s → 2s → 4s，上限 4s
  private static readonly RECONNECT_BACKOFF_MS: number[] = [1000, 2000, 4000];
  private wsUrl: string = '';
  private reportedEnd: number = 0;
  private reconnects: number = 0;
  private finishing: boolean = false;
  private closeWaiters: (() => void)[] = [];
  // 累积全文与服务端已提交前缀：客户端在 VAD 停顿时提交增量句
  private lastFullText: string = '';
  private committed: string = '';
  private reconnecting: boolean = false;
  private reconnectAttempt: number = 0;
  private reconnectTimer: number = -1;
  private connectTimer: number = -1;
  private everOpened: boolean = false;
  private connectFailReported: boolean = false;

  /** 服务端错误/断线后重建会话（保留用户会议状态），退避 1s/2s/4s 上限 */
  private reconnectNow(): void {
    if (this.closed || this.finishing) {
      return;
    }
    this.clearConnectTimer();
    try {
      if (this.ws !== null) {
        this.ws.close();
      }
    } catch (e) {
      // ignore
    }
    this.ws = null;
    this.opened = false;
    this.seq = 1;
    this.reportedEnd = 0;
    this.lastFullText = '';
    this.committed = '';
    this.scheduleReconnect();
  }

  private clearConnectTimer(): void {
    if (this.connectTimer >= 0) {
      clearTimeout(this.connectTimer);
      this.connectTimer = -1;
    }
  }

  private clearReconnectTimer(): void {
    if (this.reconnectTimer >= 0) {
      clearTimeout(this.reconnectTimer);
      this.reconnectTimer = -1;
    }
  }

  private scheduleReconnect(): void {
    if (this.closed || this.finishing || this.reconnectTimer >= 0) {
      return;
    }
    const idx: number = Math.min(this.reconnectAttempt,
      DoubaoAsrStream.RECONNECT_BACKOFF_MS.length - 1);
    const delay: number = DoubaoAsrStream.RECONNECT_BACKOFF_MS[idx];
    this.reconnectAttempt++;
    this.reconnecting = true;
    this.reconnectTimer = setTimeout((): void => {
      this.reconnectTimer = -1;
      this.reconnecting = false;
      // stop/close 后定时器不再拉起新连接，避免与停止状态竞争
      if (!this.closed && !this.finishing) {
        this.openSocket();
      }
    }, delay);
  }

  private describeConnectError(code: number, message: string): string {
    const m: string = message ?? '';
    const lower: string = m.toLowerCase();
    const authHint: boolean = code === 401 || code === 403 ||
      lower.indexOf('401') >= 0 || lower.indexOf('403') >= 0 ||
      lower.indexOf('auth') >= 0 || lower.indexOf('token') >= 0 ||
      lower.indexOf('forbidden') >= 0 || lower.indexOf('unauthorized') >= 0;
    if (authHint) {
      return `豆包语音鉴权失败（${code}）：请检查 AppId / AccessKey`;
    }
    const detail: string = m.length > 0 ? `：${m}` : '';
    return `豆包流式连接失败（${code}）${detail}`;
  }

  constructor(config: DoubaoAsrConfig, callbacks: AsrCallbacks) {
    this.config = config;
    this.callbacks = callbacks;
  }

  connect(wsUrl: string): void {
    this.wsUrl = wsUrl;
    this.startedAt = Date.now();
    this.sessionId = `mm_${this.startedAt.toString(36)}`;
    this.seq = 1;
    this.opened = false;
    this.closed = false;
    this.finishing = false;
    this.everOpened = false;
    this.connectFailReported = false;
    this.reconnectAttempt = 0;
    this.reconnects = 0;
    this.pending = [];
    this.clearConnectTimer();
    this.clearReconnectTimer();
    this.openSocket();
  }

  private openSocket(): void {
    if (this.closed || this.finishing) {
      return;
    }
    this.clearConnectTimer();
    const sock: webSocket.WebSocket = webSocket.createWebSocket();
    this.ws = sock;
    // 4 秒内未完成握手：首次连接失败上报可读错误（由上层回退 DeepSeek/端侧）；
    // 已成功连接过的重连则继续按退避重试，不误报鉴权错误。
    this.connectTimer = setTimeout((): void => {
      this.connectTimer = -1;
      if (this.closed || this.finishing || this.opened) {
        return;
      }
      if (!this.everOpened) {
        if (this.connectFailReported) {
          return;
        }
        this.connectFailReported = true;
        console.error('[Doubao ASR] first connect timeout (4s)');
        this.callbacks.onError(1003, '豆包流式连接超时（4 秒内未建立连接）');
      } else {
        console.warn('[Doubao ASR] reconnect timeout, retry with backoff');
      }
      try {
        if (this.ws !== null) {
          this.ws.close();
        }
      } catch (e) {
        // ignore
      }
    }, DoubaoAsrStream.CONNECT_TIMEOUT_MS);
    sock.on('open', () => {
      if (this.ws !== sock) {
        return;
      }
      if (this.closed || this.finishing) {
        return;
      }
      this.clearConnectTimer();
      this.opened = true;
      this.everOpened = true;
      this.connectFailReported = false;
      this.reconnectAttempt = 0;
      this.reconnecting = false;
      this.sendFullClientRequest();
      // 连接建立前缓存的音频立即补发，避免首句被丢弃
      const buffered: Uint8Array[] = this.pending;
      this.pending = [];
      for (const frame of buffered) {
        if (this.closed) {
          break;
        }
        this.sendFrame(frame);
      }
      this.callbacks.onOpen();
    });
    sock.on('message', (err: BusinessError, data: string | ArrayBuffer) => {
      if (this.ws !== sock) {
        return;
      }
      // err 参数在部分系统版本为占位对象，不能据此丢弃正常数据
      if (data === undefined || data === null) {
        return;
      }
      this.handleMessage(data);
    });
    sock.on('error', (err: BusinessError) => {
      if (this.ws !== sock) {
        return;
      }
      console.error(`[Doubao ASR] ws error ${err.code} ${err.message}`);
      if (this.closed || this.finishing) {
        return;
      }
      // 200 常见于服务端正常结束连接，交由 close 事件处理重连
      if (err.code === 200) {
        return;
      }
      if (!this.everOpened) {
        if (this.connectFailReported) {
          return;
        }
        this.connectFailReported = true;
        this.clearConnectTimer();
        this.callbacks.onError(err.code, this.describeConnectError(err.code, err.message));
        return;
      }
      this.callbacks.onError(err.code, err.message);
    });
    sock.on('close', () => {
      if (this.ws !== sock) {
        return;
      }
      this.clearConnectTimer();
      this.opened = false;
      this.resolveCloseWaiters();
      this.callbacks.onClose();
      if (this.closed || this.finishing) {
        return;
      }
      if (!this.everOpened) {
        // 首次连接被关闭（鉴权失败/网络不可达）：上报一次后不再自行重连，交由上层回退
        if (!this.connectFailReported) {
          this.connectFailReported = true;
          this.callbacks.onError(1004, '豆包流式连接失败：连接在建立前被关闭（请检查网络或密钥）');
        }
        return;
      }
      // 已连接过：服务端断开后自动重连（1s/2s/4s 上限），停止流程不重连
      this.seq = 1;
      this.reportedEnd = 0;
      this.lastFullText = '';
      this.committed = '';
      this.scheduleReconnect();
    });
    // 鉴权头：App ID + Access Token 使用 X-Api-App-Key + X-Api-Access-Key；
    // 仅 API Key（无 App ID）时使用 X-Api-Key。
    const header: Record<string, string> = {
      'X-Api-Resource-Id': this.config.resourceId,
      'X-Api-Connect-Id': this.sessionId
    };
    if (this.config.appId.length > 0) {
      header['X-Api-App-Key'] = this.config.appId;
      header['X-Api-Access-Key'] = this.config.accessToken;
    } else {
      header['X-Api-Key'] = this.config.accessToken;
    }
    try {
      sock.connect(this.wsUrl, { header: header });
    } catch (e) {
      const err = e as BusinessError;
      console.error(`[Doubao ASR] connect throw ${err.code} ${err.message}`);
      if (!this.closed && !this.finishing) {
        this.clearConnectTimer();
        if (!this.everOpened && !this.connectFailReported) {
          this.connectFailReported = true;
          this.callbacks.onError(err.code ?? 1005, this.describeConnectError(err.code ?? 1005, err.message));
        } else if (this.everOpened) {
          this.scheduleReconnect();
        }
      }
    }
  }

  /** 发送 16k/16bit/mono 裸 PCM 音频帧；连接/握手未完成时有界缓存，openSocket 后冲刷 */
  sendAudio(pcm: ArrayBuffer): void {
    if (this.closed || pcm.byteLength === 0) {
      return;
    }
    const bytes: Uint8Array = new Uint8Array(pcm);
    if (this.ws === null || !this.opened) {
      if (this.pending.length >= DoubaoAsrStream.MAX_PENDING_FRAMES) {
        this.pending.shift();
      }
      const copy: Uint8Array = new Uint8Array(bytes.length);
      copy.set(bytes);
      this.pending.push(copy);
      return;
    }
    this.sendFrame(bytes);
  }

  /** 等待服务端关闭/结束（带超时），供停止时收尾避免最后一句丢失 */
  waitClosed(timeoutMs: number): Promise<void> {
    if (this.closed || this.ws === null || (this.finishing && !this.opened)) {
      return Promise.resolve();
    }
    return new Promise<void>((resolve: () => void): void => {
      let done: boolean = false;
      const finish: () => void = (): void => {
        if (done) {
          return;
        }
        done = true;
        resolve();
      };
      this.closeWaiters.push(finish);
      setTimeout((): void => {
        finish();
      }, timeoutMs);
    });
  }

  private resolveCloseWaiters(): void {
    const waiters: (() => void)[] = this.closeWaiters;
    this.closeWaiters = [];
    for (const w of waiters) {
      w();
    }
  }

  private sendFrame(payload: Uint8Array): void {
    if (this.ws === null || this.closed) {
      return;
    }
    this.seq += 1;
    // 不携带 sequence，由服务端自动分配编号：避免任何一帧丢失导致全局序号错乱
    const msg: Uint8Array = new Uint8Array(4 + 4 + payload.length);
    msg.set(DoubaoAsrStream.header(MSG_AUDIO_ONLY, FLAG_NONE, SER_RAW, COMP_NONE), 0);
    DoubaoAsrStream.writeU32(msg, 4, payload.length);
    msg.set(payload, 8);
    this.sendBinary(msg.buffer as ArrayBuffer);
  }

  /** 结束：发送 last 音频包（空负载） */
  finish(): void {
    this.finishing = true;
    this.clearConnectTimer();
    this.clearReconnectTimer();
    this.reconnecting = false;
    if (this.ws === null || this.closed) {
      this.resolveCloseWaiters();
      return;
    }
    if (!this.opened) {
      // 尚未握手完成：放弃待发队列并触发收尾
      this.pending = [];
      this.resolveCloseWaiters();
      return;
    }
    const msg: Uint8Array = new Uint8Array(8);
    msg.set(DoubaoAsrStream.header(MSG_AUDIO_ONLY, FLAG_LAST_NO_SEQ, SER_RAW, COMP_NONE), 0);
    DoubaoAsrStream.writeU32(msg, 4, 0);
    this.sendBinary(msg.buffer as ArrayBuffer);
  }

  close(): void {
    this.closed = true;
    this.opened = false;
    this.clearConnectTimer();
    this.clearReconnectTimer();
    this.reconnecting = false;
    this.pending = [];
    this.resolveCloseWaiters();
    if (this.ws !== null) {
      try {
        this.ws.close();
      } catch (e) {
        // ignore
      }
      this.ws = null;
    }
  }

  private sendFullClientRequest(): void {
    const request: DbFullRequest = {
      user: { uid: 'yixiang_user' },
      audio: {
        format: 'pcm', rate: 16000, bits: 16, channel: 1, codec: 'raw',
        language: this.config.language
      },
      request: {
        model_name: 'bigmodel',
        enable_itn: true,
        enable_punc: true,
        enable_ddc: true,
        show_utterances: true,
        result_type: 'full',
        end_window_size: 600
      }
    };
    if (this.config.hotWords.length > 0) {
      request.request.hotwords = this.config.hotWords;
    }
    const enc: util.TextEncoder = new util.TextEncoder();
    const payload: Uint8Array = enc.encodeInto(JSON.stringify(request));
    const msg: Uint8Array = new Uint8Array(4 + 4 + payload.length);
    msg.set(DoubaoAsrStream.header(MSG_FULL_CLIENT, FLAG_NONE, SER_JSON, COMP_NONE), 0);
    DoubaoAsrStream.writeU32(msg, 4, payload.length);
    msg.set(payload, 8);
    this.sendBinary(msg.buffer as ArrayBuffer);
  }

  private sendBinary(buf: ArrayBuffer): void {
    if (this.ws === null) {
      return;
    }
    try {
      this.ws.send(buf);
    } catch (e) {
      const err = e as BusinessError;
      this.callbacks.onError(err.code, err.message);
    }
  }

  private static header(type: number, flags: number, ser: number, comp: number): Uint8Array {
    const h: Uint8Array = new Uint8Array(4);
    h[0] = (0x1 << 4) | 0x1;             // version=1, header_size=1(4字节)
    h[1] = ((type & 0x0F) << 4) | (flags & 0x0F);
    h[2] = ((ser & 0x0F) << 4) | (comp & 0x0F);
    h[3] = 0x00;
    return h;
  }

  private static writeU32(arr: Uint8Array, offset: number, value: number): void {
    arr[offset] = (value >>> 24) & 0xFF;
    arr[offset + 1] = (value >>> 16) & 0xFF;
    arr[offset + 2] = (value >>> 8) & 0xFF;
    arr[offset + 3] = value & 0xFF;
  }

  private static readU32(arr: Uint8Array, offset: number): number {
    return ((arr[offset] << 24) | (arr[offset + 1] << 16) | (arr[offset + 2] << 8) | arr[offset + 3]) >>> 0;
  }

  private handleMessage(data: string | ArrayBuffer): void {
    if (typeof data === 'string') {
      this.parseJson(data);
      return;
    }
    const bytes: Uint8Array = new Uint8Array(data as ArrayBuffer);
    if (bytes.length < 4) {
      return;
    }
    const headerUnits: number = bytes[0] & 0x0F;
    const headerBytes: number = headerUnits * 4;
    const msgType: number = (bytes[1] >> 4) & 0x0F;
    const flags: number = bytes[1] & 0x0F;
    let offset: number = headerBytes;

    if (msgType === MSG_ERROR) {
      const code: number = offset + 4 <= bytes.length ? DoubaoAsrStream.readU32(bytes, offset) : -1;
      offset += 4;
      const size: number = offset + 4 <= bytes.length ? DoubaoAsrStream.readU32(bytes, offset) : 0;
      offset += 4;
      const msg: string = size > 0 && offset + size <= bytes.length
        ? util.TextDecoder.create('utf-8').decodeToString(bytes.subarray(offset, offset + size))
        : 'ASR server error';
      console.error(`[Doubao ASR] server error ${code} ${msg}`);
      // 先保住已识别内容，再上报真实错误（首连期间由上层回退；已有结果时上层忽略并静默重连）
      this.commit();
      this.callbacks.onError(code > 0 ? code : 1010, msg.length > 0 ? msg : `ASR 服务端错误 ${code}`);
      this.reconnectNow();
      return;
    }
    if (msgType !== MSG_SERVER_RESP && msgType !== MSG_SERVER_ACK) {
      return;
    }
    if ((flags & FLAG_POS_SEQ) !== 0) {
      offset += 4; // 跳过 sequence
    }
    if (offset + 4 > bytes.length) {
      return;
    }
    const size: number = DoubaoAsrStream.readU32(bytes, offset);
    offset += 4;
    if (size <= 0 || offset + size > bytes.length) {
      return;
    }
    const body: Uint8Array = bytes.subarray(offset, offset + size);
    const text: string = util.TextDecoder.create('utf-8').decodeToString(body);
    this.parseJson(text);
  }

  /** 服务端累积全文作为实时字幕；句由客户端 VAD 停顿时提交（commit） */
  private parseJson(text: string): void {
    try {
      const obj: Record<string, Object> = JSON.parse(text) as Record<string, Object>;
      const result: Record<string, Object> | undefined = obj['result'] as Record<string, Object> | undefined;
      if (result === undefined) {
        return;
      }
      const textVal: string = (result['text'] as string) ?? '';
      if (textVal.length > 0) {
        this.lastFullText = textVal;
        // 只展示尚未提交的新增部分（按最长公共前缀），避免与已上屏句子重复
        let fresh: string = textVal;
        if (this.committed.length > 0) {
          const max: number = Math.min(this.committed.length, textVal.length);
          let start: number = 0;
          while (start < max && this.committed.charAt(start) === textVal.charAt(start)) {
            start++;
          }
          fresh = textVal.substring(start);
        }
        if (fresh.trim().length >= 2) {
          this.callbacks.onPartial(fresh);
        }
      }
    } catch (e) {
      console.error(`[Doubao] parse ASR message error: ${JSON.stringify(e)}`);
    }
  }

  /** VAD 停顿：把累积全文相对已提交部分的新增内容作为一句 final 上报 */
  commit(): void {
    const full: string = this.lastFullText;
    if (full.length === 0 || full === this.committed) {
      return;
    }
    let start: number = 0;
    if (this.committed.length > 0) {
      const max: number = Math.min(this.committed.length, full.length);
      while (start < max && this.committed.charAt(start) === full.charAt(start)) {
        start++;
      }
    }
    const delta: string = full.substring(start).trim();
    this.committed = full;
    if (delta.length >= 2) {
      const ev: RecognitionEvent = {
        utteranceId: `utt_${this.sessionId}_${Date.now()}`,
        text: delta,
        isFinal: true,
        confidence: 1.0,
        startTimeMs: Date.now() - 800,
        endTimeMs: Date.now(),
        language: this.config.language
      };
      this.callbacks.onFinal(ev);
    }
    // 句子已落地：清空"正在识别"行，避免说完后还挂着残留文本
    this.callbacks.onPartial('');
  }
}

/** 语音合成已全面停用：闻简语音输出统一走豆包 Seeduplex 3.0 全双工实时语音（DuplexRealtimeVoice），
 *  不再调用任何 HTTP / 本地 TTS 合成。保留类名以兼容旧引用（不再发起网络合成）。 */
export class DoubaoTts {
  available(): boolean {
    return false;
  }

  /** 已停用：调用即返回明确错误，不再合成音频 */
  async synthesize(text: string, voice: string, outputPath: string, emotionTags: string[] = []): Promise<string> {
    throw new Error('语音合成已停用：请使用全双工实时语音（DuplexRealtimeVoice）');
  }
}
