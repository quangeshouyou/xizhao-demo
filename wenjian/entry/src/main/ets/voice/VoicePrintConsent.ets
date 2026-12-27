// 声纹合规守卫（第 41 轮 PIPL / GB/T 45574-2025 / GB/T 40660-2021）
// 声纹属敏感个人信息：单独明示同意 + 个人信息保护影响评估(PIA) + 可撤回 + 彻底删除。
// 禁止永久/无限/可转授权概括性授权；撤回后必须彻底删除原始生物样本。

import { auditLog } from '../security/AuditLog';

export interface VoicePrintConsentRecord {
  granted: boolean;
  grantedAt: number;
  purpose: string;              // 明确用途（仅说话人区分）
  retentionMs: number;          // 存储期限（明确，不得永久）
  expiryAt: number;             // 到期自动删除
  revocable: boolean;           // 可撤回
  canTransfer: boolean;         // 禁止转授权
  piaDone: boolean;             // 已完成个人信息保护影响评估
  visibleIndicator: boolean;    // 采集状态持续可见提示
}

export class VoicePrintConsent {
  private static instance: VoicePrintConsent = new VoicePrintConsent();
  private record: VoicePrintConsentRecord | null = null;

  static getInstance(): VoicePrintConsent {
    return VoicePrintConsent.instance;
  }

  /** 单独明示同意：用途/期限/销毁方式明确，不与产品服务强制捆绑 */
  grant(purpose: string, retentionMs: number, piaDone: boolean): boolean {
    // 拒绝永久授权（retentionMs<=0 视为永久）
    if (retentionMs <= 0) {
      auditLog.append('CONSENT_REJECT', 'voiceprint', '拒绝永久/无限期声纹授权');
      return false;
    }
    // 强制 PIA
    if (!piaDone) {
      auditLog.append('CONSENT_REJECT', 'voiceprint', '未完成个人信息保护影响评估(PIA)');
      return false;
    }
    this.record = {
      granted: true,
      grantedAt: Date.now(),
      purpose: purpose,
      retentionMs: retentionMs,
      expiryAt: Date.now() + retentionMs,
      revocable: true,
      canTransfer: false,
      piaDone: true,
      visibleIndicator: true
    };
    auditLog.append('CONSENT_GRANT', 'voiceprint', `用途:${purpose} 期限:${retentionMs}ms PIA:通过`);
    return true;
  }

  /** 是否允许采集声纹（含到期检查） */
  canCollect(): boolean {
    if (this.record === null || !this.record.granted) {
      return false;
    }
    if (Date.now() > this.record.expiryAt) {
      // 到期自动失效并清理
      this.revoke();
      return false;
    }
    return true;
  }

  getConsent(): VoicePrintConsentRecord | null {
    return this.record;
  }

  /** 撤回同意：必须彻底删除原始生物样本（由调用方执行实际删除） */
  revoke(): boolean {
    if (this.record === null) {
      return false;
    }
    auditLog.append('CONSENT_REVOKE', 'voiceprint', '用户撤回同意，须彻底删除原始声纹样本及派生 embedding');
    this.record = null;
    return true;
  }

  /** 导出合规声明（供设置页/隐私政策展示） */
  complianceSummary(): string {
    if (this.record === null) {
      return '声纹识别未启用；如需说话人区分，请单独授权。';
    }
    const days = Math.floor(this.record.retentionMs / (24 * 60 * 60 * 1000));
    return `声纹仅用于${this.record.purpose}；保存${days}天；采集状态持续可见；可随时撤回并彻底删除；禁止转授权。`;
  }
}

export const voicePrintConsent: VoicePrintConsent = VoicePrintConsent.getInstance();
