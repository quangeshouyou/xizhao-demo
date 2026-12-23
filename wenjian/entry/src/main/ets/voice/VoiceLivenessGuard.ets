// 语音鉴伪 / 活体检测（端侧轻量重放检测 + 云端高可信鉴伪 API）。
// 风险：攻击者用 TTS 克隆声纹或录音重放冒充说话人（ASI03 身份滥用）。
// 本应用策略：声纹识别走端侧 embedding（辅助），高可信身份判定调用云端鉴伪 API。

import { http } from '@kit.NetworkKit';
import { voicePrintConsent } from './VoicePrintConsent';
import { auditLog } from '../security/AuditLog';

export interface LivenessVerdict {
  isLive: boolean;
  confidence: number;
  method: string;
  reason: string;
}

export class VoiceLivenessGuard {
  private static instance: VoiceLivenessGuard = new VoiceLivenessGuard();
  private replayWindowMs: number = 3 * 1000;
  private lastEnergySignature: string = '';
  private lastSignatureAt: number = 0;

  static getInstance(): VoiceLivenessGuard {
    return VoiceLivenessGuard.instance;
  }

  /**
   * 轻量重放检测（端侧辅助）：
   * 完全相同的能量指纹在短时间内重复出现 → 疑似录音重放。
   * 真正的高可信鉴伪（防 TTS 克隆）应调用云端鉴伪 API。
   */
  checkReplay(pcm: ArrayBuffer): LivenessVerdict {
    if (!voicePrintConsent.canCollect()) {
      return { isLive: false, confidence: 0, method: 'none', reason: '声纹未授权' };
    }
    const sig = this.energySignature(pcm);
    const now = Date.now();
    if (sig === this.lastEnergySignature && now - this.lastSignatureAt < this.replayWindowMs) {
      auditLog.append('REPLAY_SUSPECT', 'voice_liveness', '检测到重复能量指纹，疑似录音重放');
      return {
        isLive: false,
        confidence: 0.9,
        method: 'energy_replay',
        reason: '短时间内重复音频指纹，疑似录音重放'
      };
    }
    this.lastEnergySignature = sig;
    this.lastSignatureAt = now;
    return { isLive: true, confidence: 0.6, method: 'energy_replay', reason: '未检测到明显重放' };
  }

  /**
   * 高可信鉴伪：向鉴伪 API 发送原始 PCM（application/octet-stream），
   * 期望返回 JSON { is_live: boolean, confidence: number }。
   * 未配置或调用失败时如实返回未通过，不伪造高置信度结果。
   */
  async checkWithCloudApi(pcm: ArrayBuffer, apiEndpoint: string): Promise<LivenessVerdict> {
    if (apiEndpoint.length === 0) {
      return {
        isLive: false,
        confidence: 0,
        method: 'cloud_unavailable',
        reason: '未配置鉴伪 API，无法进行高可信活体判定'
      };
    }
    const req: http.HttpRequest = http.createHttp();
    try {
      const res: http.HttpResponse = await req.request(apiEndpoint, {
        method: http.RequestMethod.POST,
        header: { 'Content-Type': 'application/octet-stream' },
        extraData: pcm,
        expectDataType: http.HttpDataType.STRING,
        connectTimeout: 8000,
        readTimeout: 15000
      });
      if (res.responseCode !== 200 || typeof res.result !== 'string') {
        auditLog.append('LIVENESS_CLOUD', 'voice_liveness', `鉴伪 API 返回异常状态码: ${res.responseCode}`);
        return {
          isLive: false, confidence: 0, method: 'cloud_api_error',
          reason: `鉴伪 API 返回异常状态码 ${res.responseCode}`
        };
      }
      let parsed: Record<string, Object> | null = null;
      try {
        parsed = JSON.parse(res.result as string) as Record<string, Object>;
      } catch (pe) {
        parsed = null;
      }
      if (parsed === null) {
        return { isLive: false, confidence: 0, method: 'cloud_api_error', reason: '鉴伪 API 返回非 JSON 响应' };
      }
      const liveRaw: Object | undefined = parsed['is_live'];
      const confRaw: Object | undefined = parsed['confidence'];
      if (typeof liveRaw !== 'boolean' || typeof confRaw !== 'number') {
        return { isLive: false, confidence: 0, method: 'cloud_api_error', reason: '鉴伪 API 响应缺少 is_live/confidence 字段' };
      }
      const conf: number = Math.max(0, Math.min(1, confRaw as number));
      auditLog.append('LIVENESS_CLOUD', 'voice_liveness',
        `云端鉴伪结果 is_live=${liveRaw as boolean} confidence=${conf.toFixed(2)}`);
      return {
        isLive: liveRaw as boolean,
        confidence: conf,
        method: 'cloud_api',
        reason: (liveRaw as boolean) ? '云端鉴伪通过' : '云端鉴伪未通过'
      };
    } catch (e) {
      auditLog.append('LIVENESS_CLOUD', 'voice_liveness', '鉴伪 API 调用失败');
      return { isLive: false, confidence: 0, method: 'cloud_api_error', reason: '鉴伪 API 调用失败（网络或证书错误）' };
    } finally {
      req.destroy();
    }
  }

  /** 能量指纹：分帧 RMS 量化（轻量，端侧可承受） */
  private energySignature(pcm: ArrayBuffer): string {
    const view = new Int16Array(pcm, 0, Math.floor(pcm.byteLength / 2));
    const bins: number[] = [];
    const binCount = 8;
    const step = Math.max(1, Math.floor(view.length / binCount));
    for (let b = 0; b < binCount; b++) {
      let energy = 0;
      let count = 0;
      for (let i = b * step; i < Math.min((b + 1) * step, view.length); i++) {
        const v = view[i] / 32768;
        energy += v * v;
        count++;
      }
      bins.push(count > 0 ? Math.round(Math.sqrt(energy / count) * 100) : 0);
    }
    return bins.join('-');
  }
}

export const voiceLivenessGuard: VoiceLivenessGuard = VoiceLivenessGuard.getInstance();
