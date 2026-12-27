// DeepSeek ASR 分段会话：3 秒一段 + 0.5 秒重叠，去重后拼接，尽量不漏字、不重复。
// 官方 ASR 为非流式；VAD 结束会立即冲刷，降低延迟。
import { DeepSeekSpeech } from '../ai/DeepSeekSpeech';

const BYTES_PER_SEC: number = 32000; // 16k * 16bit * mono
// 定时兜底 5 秒：连续发言也保持准实时出字；自然停顿由 VAD 提前冲刷
const CHUNK_MS: number = 5000;
const OVERLAP_BYTES: number = 32000; // 1s 重叠，跨切点不丢字

export class DeepSeekAsrSession {
  private chunks: Uint8Array[] = [];
  private bytes: number = 0;
  private timer: number = -1;
  private running: boolean = false;
  private busy: boolean = false;
  private pending: boolean = false;
  private segStart: number = 0;
  private lastTail: string = '';
  private onText: (text: string, startMs: number, endMs: number) => void = (): void => {};
  private onAudio: (pcm: ArrayBuffer) => void = (): void => {};
  private onError: (message: string) => void = (): void => {};
  private reportedError: boolean = false;
  /** 会话代际：start/abort 递增，在途转写返回后必须与当前代际一致才允许上屏 */
  private generation: number = 0;

  private static wav(pcm: Uint8Array): ArrayBuffer {
    const ab: ArrayBuffer = new ArrayBuffer(44 + pcm.length);
    const v: DataView = new DataView(ab);
    const str = (off: number, s: string): void => {
      for (let i: number = 0; i < s.length; i++) {
        v.setUint8(off + i, s.charCodeAt(i));
      }
    };
    str(0, 'RIFF');
    v.setUint32(4, 36 + pcm.length, true);
    str(8, 'WAVE');
    str(12, 'fmt ');
    v.setUint32(16, 16, true);
    v.setUint16(20, 1, true);
    v.setUint16(22, 1, true);
    v.setUint32(24, 16000, true);
    v.setUint32(28, 32000, true);
    v.setUint16(32, 2, true);
    v.setUint16(34, 16, true);
    str(36, 'data');
    v.setUint32(40, pcm.length, true);
    new Uint8Array(ab, 44).set(pcm);
    return ab;
  }

  /** 去掉空白与标点，用于跨切点去重匹配 */
  private static norm(s: string): string {
    return s.replace(/[\s，。！？、；：,.!?;:]/g, '');
  }

  private static overlapMerge(tail: string, text: string): string {
    const t: string = text.trim();
    if (tail.length === 0) {
      return t;
    }
    const tn: string = DeepSeekAsrSession.norm(t);
    const tailN: string = DeepSeekAsrSession.norm(tail);
    const max: number = Math.min(24, tailN.length, tn.length);
    for (let k: number = max; k >= 2; k--) {
      if (tailN.endsWith(tn.substring(0, k))) {
        // 从原文中跳过前 k 个有效字符（含其间标点），返回剩余部分
        let count: number = 0;
        let idx: number = 0;
        while (idx < t.length && count < k) {
          if (DeepSeekAsrSession.norm(t.charAt(idx)).length > 0) {
            count++;
          }
          idx++;
        }
        const rest: string = t.substring(idx).trim();
        // 剩余过短则视为整段重复
        return rest.length > 0 ? rest : '';
      }
    }
    return t;
  }

  start(onText: (text: string, startMs: number, endMs: number) => void,
    onAudio?: (pcm: ArrayBuffer) => void,
    onError?: (message: string) => void): void {
    this.generation++;
    this.chunks = [];
    this.bytes = 0;
    this.busy = false;
    this.pending = false;
    this.running = true;
    this.reportedError = false;
    this.lastTail = '';
    this.segStart = Date.now();
    this.onText = onText;
    this.onAudio = onAudio ?? ((): void => {});
    this.onError = onError ?? ((): void => {});
    if (this.timer >= 0) {
      clearInterval(this.timer);
    }
    this.timer = setInterval((): void => { void this.flush(false); }, CHUNK_MS);
  }

  push(pcm: ArrayBuffer): void {
    if (!this.running || pcm.byteLength === 0) {
      return;
    }
    const src: Uint8Array = new Uint8Array(pcm);
    const copy: Uint8Array = new Uint8Array(src.length);
    copy.set(src);
    this.chunks.push(copy);
    this.bytes += copy.length;
    // 网络长时间未返回时缓冲上限 30 秒，丢弃最旧音频防止内存无界增长
    const maxBytes: number = 30 * BYTES_PER_SEC;
    while (this.bytes > maxBytes && this.chunks.length > 1) {
      const dropped: Uint8Array | undefined = this.chunks.shift();
      if (dropped !== undefined) {
        this.bytes -= dropped.length;
      }
    }
  }

  /** VAD 检测到一句话结束：立即整段冲刷（无重叠，避免重复上屏） */
  flushNow(): void {
    void this.flush(true);
  }

  private async flush(force: boolean, allowStopped: boolean = false): Promise<void> {
    if (!this.running && !allowStopped) {
      return;
    }
    if (this.busy) {
      this.pending = true;
      return;
    }
    if (this.bytes === 0) {
      return;
    }
    if (!force && this.bytes < BYTES_PER_SEC) {
      return;
    }
    this.busy = true;
    this.pending = false;
    const gen: number = this.generation;
    const total: number = this.bytes;
    const merged: Uint8Array = new Uint8Array(total);
    let off: number = 0;
    for (const c of this.chunks) {
      merged.set(c, off);
      off += c.length;
    }
    // 保留 0.5s 重叠给下一段，避免在词中间切断
    const keep: number = force ? 0 : Math.min(OVERLAP_BYTES, merged.length);
    const tail: Uint8Array = keep > 0
      ? merged.slice(merged.length - keep)
      : new Uint8Array(0);
    this.chunks = keep > 0 ? [tail] : [];
    this.bytes = tail.length;
    const start: number = this.segStart;
    this.segStart = Date.now() - Math.round(keep / BYTES_PER_SEC * 1000);
    try {
      // 先把整段 PCM 交给上层做声纹聚类（按音色区分说话人）
      this.onAudio(merged.buffer.slice(0));
      const text: string = await DeepSeekSpeech.transcribe(DeepSeekAsrSession.wav(merged));
      // 在途期间被 abort/restart（代际变化）或会话已停止：丢弃旧结果，防止污染新会话
      if (gen !== this.generation) {
        return;
      }
      if (!this.running && !allowStopped) {
        return;
      }
      if (text.length > 0) {
        // 仅定时切段需要去重（重叠 1.2s）；VAD 整段冲刷无重叠
        const mergedText: string = keep > 0
          ? DeepSeekAsrSession.overlapMerge(this.lastTail, text)
          : text.trim();
        this.lastTail = DeepSeekAsrSession.norm(text).slice(-25);
        if (mergedText.length > 0) {
          this.onText(mergedText, start, Date.now());
        }
      }
    } catch (e) {
      console.error(`[DeepSeekAsr] ${JSON.stringify(e)}`);
      if (gen !== this.generation) {
        return;
      }
      if (!this.reportedError && (this.running || allowStopped)) {
        this.reportedError = true;
        let msg: string = '';
        if (e instanceof Error) {
          msg = (e as Error).message;
        } else {
          try {
            msg = JSON.stringify(e);
          } catch (err) {
            msg = `${e}`;
          }
        }
        this.onError(msg.length > 0 ? msg : '语音识别请求失败');
      }
    } finally {
      if (gen === this.generation) {
        this.busy = false;
        if (this.pending && this.running) {
          void this.flush(false);
        }
      }
    }
  }

  /** 立即中止（离线降级/切换后端时使用）：不发网络请求、不等待在途结果 */
  abort(): void {
    // 递增代际：在途转写返回后会被丢弃，不再上屏/报错
    this.generation++;
    this.running = false;
    if (this.timer >= 0) {
      clearInterval(this.timer);
      this.timer = -1;
    }
    this.busy = false;
    this.pending = false;
    this.chunks = [];
    this.bytes = 0;
  }

  async stop(): Promise<void> {
    this.running = false;
    if (this.timer >= 0) {
      clearInterval(this.timer);
      this.timer = -1;
    }
    // 等待在途转写结束（有上限），再把尾段音频真正冲刷出去，避免停止时最后一句丢失
    let waited: number = 0;
    while (this.busy && waited < 8000) {
      await new Promise<void>((resolve: () => void): void => {
        setTimeout(resolve, 50);
      });
      waited += 50;
    }
    this.pending = false;
    if (!this.busy) {
      await this.flush(true, true);
    }
  }
}
