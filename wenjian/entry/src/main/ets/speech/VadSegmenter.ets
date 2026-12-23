// 端点检测（VAD）：基于短时能量 + 静音超时的流式分段，并标记可能的说话人切换。
// 生产环境可替换为系统 VAD 或 sherpa-onnx VAD，接口保持不变。
import { VadSegmentEvent } from '../data/Models';

export interface VadConfig {
  /** 采样率，默认 16000 */
  sampleRate: number;
  /** 归一化能量阈值，超过则判为语音 */
  energyThreshold: number;
  /** 连续静音多少毫秒后切段 */
  silenceMs: number;
  /** 最短语音段（毫秒），过短则丢弃 */
  minSpeechMs: number;
  /** 相邻段能量突变比例，超过则疑似换人 */
  speakerChangeRatio: number;
}

const DEFAULT_CONFIG: VadConfig = {
  sampleRate: 16000,
  energyThreshold: 0.012,
  // 800ms：句间停顿提交；避免把词间停顿切断（逗号断词）
  silenceMs: 800,
  minSpeechMs: 300,
  speakerChangeRatio: 2.4
};

export class VadSegmenter {
  private cfg: VadConfig;
  private inSpeech: boolean = false;
  private speechStartMs: number = 0;
  private lastVoiceMs: number = 0;
  private segmentSeq: number = 0;
  private lastEnergy: number = 0;

  constructor(cfg: VadConfig = DEFAULT_CONFIG) {
    this.cfg = cfg;
  }

  /** 计算一帧 PCM 的归一化 RMS 能量 */
  rms(pcm: ArrayBuffer): number {
    if (pcm.byteLength < 2) {
      return 0;
    }
    const view = new Int16Array(pcm, 0, Math.floor(pcm.byteLength / 2));
    let sum: number = 0;
    for (let i: number = 0; i < view.length; i++) {
      const s: number = view[i] / 32768;
      sum += s * s;
    }
    return Math.sqrt(sum / view.length);
  }

  /** 喂入一帧音频，返回本帧触发的 VAD 事件（通常 0 或 1 个） */
  feed(pcm: ArrayBuffer, nowMs: number): VadSegmentEvent[] {
    const events: VadSegmentEvent[] = [];
    const energy: number = this.rms(pcm);
    const voiced: boolean = energy >= this.cfg.energyThreshold;

    if (voiced) {
      this.lastVoiceMs = nowMs;
      if (!this.inSpeech) {
        this.inSpeech = true;
        this.speechStartMs = nowMs;
      }
    } else if (this.inSpeech) {
      const silenceFor: number = nowMs - this.lastVoiceMs;
      if (silenceFor >= this.cfg.silenceMs) {
        events.push(this.closeSegment(nowMs, energy));
        this.inSpeech = false;
      }
    }
    this.lastEnergy = energy;
    return events;
  }

  /** 强制结束当前段（停止录音时调用） */
  flush(nowMs: number): VadSegmentEvent[] {
    if (!this.inSpeech) {
      return [];
    }
    const event: VadSegmentEvent = this.closeSegment(nowMs, this.lastEnergy);
    this.inSpeech = false;
    return [event];
  }

  private closeSegment(endMs: number, energy: number): VadSegmentEvent {
    const duration: number = endMs - this.speechStartMs;
    const ratio: number = this.lastEnergy > 0.001 ? energy / this.lastEnergy : 1;
    this.segmentSeq++;
    return {
      segmentId: `vad_${this.segmentSeq}_${this.speechStartMs}`,
      startTimeMs: this.speechStartMs,
      endTimeMs: endMs,
      energyDelta: energy - this.lastEnergy,
      possibleSpeakerChange: duration >= this.cfg.minSpeechMs &&
        (ratio > this.cfg.speakerChangeRatio || ratio < 1 / this.cfg.speakerChangeRatio)
    };
  }

  reset(): void {
    this.inSpeech = false;
    this.speechStartMs = 0;
    this.lastVoiceMs = 0;
    this.segmentSeq = 0;
    this.lastEnergy = 0;
  }
}
