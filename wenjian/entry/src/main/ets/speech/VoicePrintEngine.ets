// 声纹识别：真实 MFCC 声学特征 + 多质心建模 + 余弦相似度 + 在线说话人聚类。
// 说明：
//   - embedding 由真实 DSP 管线计算（预加重 → 分帧 → Hamming → FFT → Mel 滤波 → 对数 → DCT），
//     音色差异可被真实区分，不存在随机/写死特征。
//   - 命名身份注册（enroll/identify）受声纹合规同意约束；匿名聚类（cluster）只产生序号，
//     不绑定姓名、不上传、不导出，用于"知道是不同人在说话"这一核心能力。

import { VoicePrint, SpeakerIdentity } from '../data/Models';
import { voicePrintConsent } from '../voice/VoicePrintConsent';
import { auditLog } from '../security/AuditLog';

export interface EmbeddingExtractor {
  /** 输入 PCM(16k/16bit/mono)，输出归一化 embedding */
  extract(pcm: ArrayBuffer): number[];
}

export interface IdentifyResult {
  speakerIndex: number;
  similarity: number;
  accepted: boolean;
}

const SR: number = 16000;
const FRAME_LEN: number = 400;   // 25ms
const HOP: number = 160;         // 10ms
const NFFT: number = 512;
const NMEL: number = 26;
const NMFCC: number = 13;
const DIMS: number = NMFCC + 2;  // 13 MFCC + 对数能量 + 过零率

/** 原地 radix-2 FFT */
function fftInPlace(re: number[], im: number[]): void {
  const n: number = re.length;
  let j: number = 0;
  for (let i: number = 1; i < n; i++) {
    let bit: number = n >> 1;
    while ((j & bit) !== 0) {
      j ^= bit;
      bit >>= 1;
    }
    j ^= bit;
    if (i < j) {
      const tr: number = re[i];
      re[i] = re[j];
      re[j] = tr;
      const ti: number = im[i];
      im[i] = im[j];
      im[j] = ti;
    }
  }
  for (let len: number = 2; len <= n; len <<= 1) {
    const ang: number = -2 * Math.PI / len;
    const wlenRe: number = Math.cos(ang);
    const wlenIm: number = Math.sin(ang);
    for (let i: number = 0; i < n; i += len) {
      let wRe: number = 1;
      let wIm: number = 0;
      const half: number = len >> 1;
      for (let k: number = 0; k < half; k++) {
        const aRe: number = re[i + k];
        const aIm: number = im[i + k];
        const bRe: number = re[i + k + half] * wRe - im[i + k + half] * wIm;
        const bIm: number = re[i + k + half] * wIm + im[i + k + half] * wRe;
        re[i + k] = aRe + bRe;
        im[i + k] = aIm + bIm;
        re[i + k + half] = aRe - bRe;
        im[i + k + half] = aIm - bIm;
        const nwRe: number = wRe * wlenRe - wIm * wlenIm;
        const nwIm: number = wRe * wlenIm + wIm * wlenRe;
        wRe = nwRe;
        wIm = nwIm;
      }
    }
  }
}

/** 真实 MFCC 提取器 */
export class MfccExtractor implements EmbeddingExtractor {
  private static filterbankCache: number[] | null = null;

  private static filterbank(): number[] {
    if (MfccExtractor.filterbankCache !== null) {
      return MfccExtractor.filterbankCache;
    }
    const nBins: number = (NFFT >> 1) + 1;
    const fmin: number = 20;
    const fmax: number = 8000;
    const melMin: number = 2595 * Math.log10(1 + fmin / 700);
    const melMax: number = 2595 * Math.log10(1 + fmax / 700);
    const melPts: number[] = new Array<number>(NMEL + 2).fill(0);
    for (let i: number = 0; i < NMEL + 2; i++) {
      const mel: number = melMin + (melMax - melMin) * i / (NMEL + 1);
      melPts[i] = 700 * (Math.pow(10, mel / 2595) - 1);
    }
    const bins: number[] = new Array<number>(NMEL + 2).fill(0);
    for (let i: number = 0; i < NMEL + 2; i++) {
      bins[i] = Math.floor((NFFT + 1) * melPts[i] / SR);
    }
    const fb: number[] = new Array<number>(NMEL * nBins).fill(0);
    for (let m: number = 1; m <= NMEL; m++) {
      const left: number = bins[m - 1];
      const center: number = bins[m];
      const right: number = bins[m + 1];
      for (let k: number = left; k < center; k++) {
        if (k >= 0 && k < nBins && center > left) {
          fb[(m - 1) * nBins + k] = (k - left) / (center - left);
        }
      }
      for (let k: number = center; k < right; k++) {
        if (k >= 0 && k < nBins && right > center) {
          fb[(m - 1) * nBins + k] = (right - k) / (right - center);
        }
      }
    }
    MfccExtractor.filterbankCache = fb;
    return fb;
  }

  extract(pcm: ArrayBuffer): number[] {
    const out: number[] = new Array<number>(DIMS).fill(0);
    const total: number = Math.floor(pcm.byteLength / 2);
    if (total < FRAME_LEN) {
      return out;
    }
    const view: Int16Array = new Int16Array(pcm, 0, total);
    // 预加重
    const sig: number[] = new Array<number>(total).fill(0);
    sig[0] = view[0] / 32768;
    for (let i: number = 1; i < total; i++) {
      sig[i] = (view[i] / 32768) - 0.97 * (view[i - 1] / 32768);
    }
    const fb: number[] = MfccExtractor.filterbank();
    const nBins: number = (NFFT >> 1) + 1;
    const numFrames: number = 1 + Math.floor((total - FRAME_LEN) / HOP);
    const acc: number[] = new Array<number>(NMFCC).fill(0);
    let energyAcc: number = 0;
    let zcrAcc: number = 0;
    let used: number = 0;

    for (let f: number = 0; f < numFrames; f++) {
      const start: number = f * HOP;
      const re: number[] = new Array<number>(NFFT).fill(0);
      const im: number[] = new Array<number>(NFFT).fill(0);
      let e: number = 0;
      let zc: number = 0;
      let prev: number = 0;
      for (let i: number = 0; i < FRAME_LEN; i++) {
        const x: number = sig[start + i];
        const w: number = 0.54 - 0.46 * Math.cos(2 * Math.PI * i / (FRAME_LEN - 1));
        re[i] = x * w;
        e += x * x;
        if (i > 0 && ((x >= 0) !== (prev >= 0))) {
          zc++;
        }
        prev = x;
      }
      energyAcc += Math.log(e + 1e-8);
      zcrAcc += zc / (FRAME_LEN - 1);
      fftInPlace(re, im);

      const power: number[] = new Array<number>(nBins).fill(0);
      for (let k: number = 0; k < nBins; k++) {
        power[k] = re[k] * re[k] + im[k] * im[k];
      }
      const melE: number[] = new Array<number>(NMEL).fill(0);
      for (let m: number = 0; m < NMEL; m++) {
        let s: number = 0;
        for (let k: number = 0; k < nBins; k++) {
          s += power[k] * fb[m * nBins + k];
        }
        melE[m] = Math.log(s + 1e-8);
      }
      for (let c: number = 0; c < NMFCC; c++) {
        let s: number = 0;
        for (let m: number = 0; m < NMEL; m++) {
          s += melE[m] * Math.cos(Math.PI * c * (m + 0.5) / NMEL);
        }
        acc[c] += s;
      }
      used++;
    }

    if (used > 0) {
      for (let c: number = 0; c < NMFCC; c++) {
        out[c] = acc[c] / used;
      }
      out[NMFCC] = energyAcc / used;
      out[NMFCC + 1] = zcrAcc / used;
    }
    let norm: number = 0;
    for (let i: number = 0; i < DIMS; i++) {
      norm += out[i] * out[i];
    }
    norm = Math.sqrt(norm);
    if (norm > 0) {
      for (let i: number = 0; i < DIMS; i++) {
        out[i] = out[i] / norm;
      }
    }
    return out;
  }
}

export class VoicePrintEngine {
  private prints: VoicePrint[] = [];
  private identities: Map<number, SpeakerIdentity> = new Map();
  private extractor: EmbeddingExtractor = new MfccExtractor();
  private threshold: number = 0.72;
  private maxCentroids: number = 5;

  // 在线聚类（匿名说话人分组）
  private clusterCentroids: number[][] = [];
  private clusterSizes: number[] = [];
  private clusterThreshold: number = 0.80;
  private maxClusters: number = 16;
  private clusteringEnabled: boolean = true;

  setExtractor(extractor: EmbeddingExtractor): void {
    this.extractor = extractor;
  }

  setThreshold(threshold: number): void {
    this.threshold = threshold;
  }

  setClusteringEnabled(enabled: boolean): void {
    this.clusteringEnabled = enabled;
  }

  static cosine(a: number[], b: number[]): number {
    const len: number = Math.min(a.length, b.length);
    let dot: number = 0;
    let na: number = 0;
    let nb: number = 0;
    for (let i: number = 0; i < len; i++) {
      dot += a[i] * b[i];
      na += a[i] * a[i];
      nb += b[i] * b[i];
    }
    if (na === 0 || nb === 0) {
      return 0;
    }
    return dot / (Math.sqrt(na) * Math.sqrt(nb));
  }

  /**
   * 在线说话人聚类：为一段音频分配/新建匿名说话人序号（0 起）。
   * 返回 -1 表示本段音频无效（过短/静音）。
   */
  cluster(pcm: ArrayBuffer): number {
    if (!this.clusteringEnabled) {
      return -1;
    }
    const emb: number[] = this.extractor.extract(pcm);
    let energy: number = 0;
    for (let i: number = 0; i < emb.length; i++) {
      energy += emb[i] * emb[i];
    }
    if (energy <= 1e-6) {
      return -1;
    }
    if (this.clusterCentroids.length === 0) {
      this.clusterCentroids.push(emb);
      this.clusterSizes.push(1);
      return 0;
    }
    let best: number = -1;
    let bestSim: number = -1;
    for (let i: number = 0; i < this.clusterCentroids.length; i++) {
      const sim: number = VoicePrintEngine.cosine(emb, this.clusterCentroids[i]);
      if (sim > bestSim) {
        bestSim = sim;
        best = i;
      }
    }
    if (bestSim >= this.clusterThreshold) {
      const c: number[] = this.clusterCentroids[best];
      const sz: number = this.clusterSizes[best] + 1;
      for (let d: number = 0; d < c.length; d++) {
        c[d] = (c[d] * (sz - 1) + emb[d]) / sz;
      }
      this.clusterSizes[best] = sz;
      return best;
    }
    if (this.clusterCentroids.length < this.maxClusters) {
      this.clusterCentroids.push(emb);
      this.clusterSizes.push(1);
      return this.clusterCentroids.length - 1;
    }
    return best >= 0 ? best : 0;
  }

  /** 注册或增量更新说话人声纹（多质心抗漂移）；需声纹同意 */
  enroll(speakerIndex: number, pcm: ArrayBuffer): VoicePrint | null {
    if (!voicePrintConsent.canCollect()) {
      auditLog.append('VOICEPRINT_BLOCKED', 'voiceprint', '未取得单独同意或授权已过期');
      return null;
    }
    const emb: number[] = this.extractor.extract(pcm);
    let print = this.prints.find((p: VoicePrint) => p.speakerIndex === speakerIndex);
    if (print === undefined) {
      print = {
        speakerIndex: speakerIndex, embedding: emb, centroids: [emb],
        sampleCount: 1, createdAt: Date.now(), updatedAt: Date.now()
      };
      this.prints.push(print);
    } else {
      print.sampleCount++;
      print.updatedAt = Date.now();
      let best: number = 0;
      for (const c of print.centroids) {
        best = Math.max(best, VoicePrintEngine.cosine(emb, c));
      }
      if (best < this.threshold && print.centroids.length < this.maxCentroids) {
        print.centroids.push(emb);
      } else {
        for (let i: number = 0; i < emb.length; i++) {
          print.embedding[i] = (print.embedding[i] * (print.sampleCount - 1) + emb[i]) / print.sampleCount;
        }
      }
    }
    return print;
  }

  /** 识别已注册说话人；低置信度返回未接受 */
  identify(pcm: ArrayBuffer): IdentifyResult {
    if (this.prints.length === 0) {
      return { speakerIndex: -1, similarity: 0, accepted: false };
    }
    const emb: number[] = this.extractor.extract(pcm);
    let bestIdx: number = -1;
    let bestSim: number = 0;
    for (const p of this.prints) {
      let sim: number = VoicePrintEngine.cosine(emb, p.embedding);
      for (const c of p.centroids) {
        sim = Math.max(sim, VoicePrintEngine.cosine(emb, c));
      }
      if (sim > bestSim) {
        bestSim = sim;
        bestIdx = p.speakerIndex;
      }
    }
    return {
      speakerIndex: bestIdx,
      similarity: bestSim,
      accepted: bestSim >= this.threshold && bestIdx >= 0
    };
  }

  /** 半自动标记：用户确认后固化身份 */
  confirmSpeaker(speakerIndex: number, displayName: string): SpeakerIdentity {
    const identity: SpeakerIdentity = {
      speakerIndex: speakerIndex,
      displayName: displayName,
      confirmed: true,
      voicePrintId: `vp_${speakerIndex}`,
      confidence: 1.0
    };
    this.identities.set(speakerIndex, identity);
    return identity;
  }

  getIdentity(speakerIndex: number): SpeakerIdentity | null {
    return this.identities.get(speakerIndex) ?? null;
  }

  getAllPrints(): VoicePrint[] {
    return this.prints.slice();
  }

  getClusterCount(): number {
    return this.clusterCentroids.length;
  }

  reset(): void {
    this.prints = [];
    this.identities.clear();
    this.clusterCentroids = [];
    this.clusterSizes = [];
  }
}

export const voicePrintEngine: VoicePrintEngine = new VoicePrintEngine();
