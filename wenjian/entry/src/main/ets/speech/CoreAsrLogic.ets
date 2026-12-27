// 端侧 Core Speech Kit 适配纯逻辑：分片、重叠去重、ID/时间/错误码映射。
// 本文件不依赖任何 @kit.* 模块，便于离线 Node 单测（scripts/test_core_asr_logic.js）。

/** 16k / 16bit / mono：每毫秒 32 字节 */
export const SAMPLE_RATE: number = 16000;
export const BYTES_PER_MS: number = 32;
/** SDK 仅接受 640 或 1280 字节音频；按 1280 字节（40ms）切片写入 */
export const CHUNK_BYTES: number = 1280;
export const SMALL_CHUNK_BYTES: number = 640;
export const CHUNK_INTERVAL_MS: number = 40;
/** 按样本累计的会话时长阈值：45s 在静音边界主动轮换，55s 硬切，避开 SDK 60s 上限 */
export const SOFT_ROTATE_MS: number = 45000;
export const HARD_ROTATE_MS: number = 55000;
/** 会话轮换时保留的尾部音频重叠（250ms，位于 200-300ms 区间） */
export const OVERLAP_MS: number = 250;
export const OVERLAP_BYTES: number = OVERLAP_MS * BYTES_PER_MS;

/** 将任意长度 PCM 切成 SDK 允许的 1280 字节块；尾部残留留待下次 */
export class PcmChunker {
  private pending: Uint8Array = new Uint8Array(0);

  push(pcm: Uint8Array): Uint8Array[] {
    const out: Uint8Array[] = [];
    if (pcm.length === 0) {
      return out;
    }
    const merged: Uint8Array = new Uint8Array(this.pending.length + pcm.length);
    merged.set(this.pending, 0);
    merged.set(pcm, this.pending.length);
    let off: number = 0;
    while (merged.length - off >= CHUNK_BYTES) {
      out.push(merged.slice(off, off + CHUNK_BYTES));
      off += CHUNK_BYTES;
    }
    this.pending = merged.slice(off);
    return out;
  }

  /** 结束/切换时冲刷：残留补齐为 1280 字节（静音零填充，满足 SDK 长度约束） */
  flush(): Uint8Array[] {
    const out: Uint8Array[] = [];
    if (this.pending.length === 0) {
      return out;
    }
    const padded: Uint8Array = new Uint8Array(CHUNK_BYTES);
    padded.set(this.pending, 0);
    out.push(padded);
    this.pending = new Uint8Array(0);
    return out;
  }

  pendingBytes(): number {
    return this.pending.length;
  }

  reset(): void {
    this.pending = new Uint8Array(0);
  }
}

/** 按样本计数维护采集时间（ms 单调递增，与墙上时钟/锁屏无关） */
export class CaptureClock {
  private byteCount: number = 0;

  addBytes(n: number): void {
    if (n > 0) {
      this.byteCount += n;
    }
  }

  ms(): number {
    return Math.floor(this.byteCount / BYTES_PER_MS);
  }

  bytes(): number {
    return this.byteCount;
  }

  reset(): void {
    this.byteCount = 0;
  }
}

/** 最长公共前缀长度 */
export function longestCommonPrefixLen(a: string, b: string): number {
  const max: number = Math.min(a.length, b.length);
  let i: number = 0;
  while (i < max && a.charAt(i) === b.charAt(i)) {
    i++;
  }
  return i;
}

/**
 * 新会话首句前缀去重：
 * 1) 新句是旧句的延续（SDK 返回累计文本）→ 裁掉公共前缀；
 * 2) 旧句尾部与重叠音频一起复读（旧句后缀 == 新句前缀）→ 裁掉重复前缀；
 * 3) 完全重复返回空串，由调用方丢弃（不重复上报 final）。
 */
export function trimOverlapText(prevTail: string, newText: string): string {
  const t: string = newText.trim();
  if (prevTail.length === 0 || t.length === 0) {
    return t;
  }
  const lcp: number = longestCommonPrefixLen(prevTail, t);
  if (lcp >= t.length && lcp >= 2) {
    return '';
  }
  if (lcp >= 2) {
    return t.substring(lcp).trim();
  }
  // 旧句后缀 vs 新句前缀（重叠音频在切点复读的常见形态）
  const maxK: number = Math.min(prevTail.length, t.length, 12);
  for (let k: number = maxK; k >= 2; k--) {
    const suffix: string = prevTail.substring(prevTail.length - k);
    if (t.startsWith(suffix)) {
      return t.substring(k).trim();
    }
  }
  return t;
}

/** 取最近一段音频尾部作为切点重叠（最多 OVERLAP_BYTES） */
export function trimOverlapAudio(recent: Uint8Array): Uint8Array {
  if (recent.length <= OVERLAP_BYTES) {
    return recent.slice();
  }
  return recent.slice(recent.length - OVERLAP_BYTES);
}

/** sessionId 仅允许字母、数字、下划线、连字符 */
export function sanitizeSessionId(raw: string): string {
  let out: string = '';
  for (let i: number = 0; i < raw.length; i++) {
    const ch: string = raw.charAt(i);
    const code: number = raw.charCodeAt(i);
    const ok: boolean = (code >= 48 && code <= 57) || (code >= 65 && code <= 90) ||
      (code >= 97 && code <= 122) || ch === '_' || ch === '-';
    out += ok ? ch : '_';
  }
  return out.length > 0 ? out : 'core';
}

/** 稳定句子 ID：<meetingId>:<captureId>:<seq> */
export function makeUtteranceId(meetingId: string, captureId: string, seq: number): string {
  const m: string = meetingId.length > 0 ? meetingId : 'meeting';
  const c: string = captureId.length > 0 ? captureId : 'capture';
  return `${m}:${c}:${seq}`;
}

export function sessionMsFromBytes(bytes: number): number {
  return Math.floor(bytes / BYTES_PER_MS);
}

/** 静音边界且接近 45s：主动轮换会话 */
export function shouldSoftRotate(sessionMs: number, silenceBoundary: boolean): boolean {
  return silenceBoundary && sessionMs >= SOFT_ROTATE_MS && sessionMs < HARD_ROTATE_MS;
}

/** 最迟 55s 硬切 */
export function shouldHardRotate(sessionMs: number): boolean {
  return sessionMs >= HARD_ROTATE_MS;
}

export interface CoreErrorAction {
  code: number;
  /** 会话超限：立即换会话继续 */
  rotate: boolean;
  /** 其它错误：重建引擎一次 */
  rebuild: boolean;
  message: string;
}

/** Core Speech Kit 错误码映射（retain 原始 code 供上报） */
export function mapCoreError(code: number, rawMessage: string): CoreErrorAction {
  if (code === 1002200003) {
    return {
      code: code, rotate: true, rebuild: false,
      message: '端侧识别会话超过 60000ms 上限，已切换新会话继续'
    };
  }
  if (code === 1002200010) {
    return {
      code: code, rotate: false, rebuild: true,
      message: '端侧写入失败（startListening 未成功或会话失效），将重建引擎'
    };
  }
  if (code === 1002200007) {
    return {
      code: code, rotate: false, rebuild: true,
      message: '端侧引擎未初始化，将重建引擎'
    };
  }
  if (code === 1002200002) {
    return {
      code: code, rotate: false, rebuild: true,
      message: '端侧启动识别失败，将重建引擎'
    };
  }
  if (code === 1002200001) {
    return {
      code: code, rotate: false, rebuild: true,
      message: '端侧引擎创建失败，将重试重建'
    };
  }
  if (code === 1002200006) {
    return {
      code: code, rotate: false, rebuild: true,
      message: '端侧引擎繁忙，将重建引擎'
    };
  }
  if (code === 1002200008) {
    return {
      code: code, rotate: false, rebuild: true,
      message: '端侧引擎正在销毁，将重建引擎'
    };
  }
  if (code === 1002200009) {
    return {
      code: code, rotate: false, rebuild: true,
      message: '端侧服务内部错误，将重建引擎'
    };
  }
  if (code === 1002200004 || code === 1002200005) {
    return {
      code: code, rotate: true, rebuild: false,
      message: '端侧会话结束/取消失败，已切换新会话'
    };
  }
  if (code === 401) {
    return {
      code: code, rotate: false, rebuild: false,
      message: `端侧参数校验失败：${rawMessage}`
    };
  }
  return {
    code: code, rotate: false, rebuild: true,
    message: `端侧识别错误：${rawMessage.length > 0 ? rawMessage : code}`
  };
}
