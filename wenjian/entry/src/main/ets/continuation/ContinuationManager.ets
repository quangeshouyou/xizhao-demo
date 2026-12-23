// 应用接续 / 跨设备流转（第 42 轮 2026 BPTA 自由流转）
// 接入路径：module.json5 continuable=true；onContinue() 保存状态；onNewWant() 恢复状态。
// 迁移内容：会议进度、逐字稿、纪要、思维图、声纹授权状态（需重新确认同意）。
// 底层 CRDT 解决并发冲突；HML 协议多对多对等安全连接。

import { meetingContext } from '../agents/MeetingContext';
import { auditLog } from '../security/AuditLog';

export interface ContinuationPayload {
  meetingId: string;
  state: string;
  snapshot: string;
  progressMs: number;
  voiceConsentRequired: boolean;   // 跨设备后声纹授权需重新确认
  timestamp: number;
}

export class ContinuationManager {
  private static instance: ContinuationManager = new ContinuationManager();

  static getInstance(): ContinuationManager {
    return ContinuationManager.instance;
  }

  /** onContinue()：保存当前会议完整状态，供目标设备无缝衔接 */
  saveState(): ContinuationPayload {
    const m = meetingContext.meeting;
    const payload: ContinuationPayload = {
      meetingId: m !== null ? m.id : '',
      state: m !== null ? m.state : 'IDLE',
      snapshot: meetingContext.snapshot(),
      progressMs: m !== null ? m.durationMs : 0,
      voiceConsentRequired: true,  // 敏感生物特征跨设备必须重新单独同意
      timestamp: Date.now()
    };
    auditLog.append('CONTINUATION_SAVE', 'continuation', `会议 ${payload.meetingId} 状态已保存`);
    return payload;
  }

  /** 将状态写入 Want，供系统流转携带（由 Ability.onContinue 调用） */
  toWantParams(payload: ContinuationPayload): Map<string, Object> {
    const out: Map<string, Object> = new Map<string, Object>();
    out.set('continuation_meeting_id', payload.meetingId);
    out.set('continuation_state', payload.state);
    out.set('continuation_snapshot', payload.snapshot);
    out.set('continuation_progress_ms', payload.progressMs);
    out.set('continuation_voice_consent', payload.voiceConsentRequired);
    out.set('continuation_timestamp', payload.timestamp);
    return out;
  }

  /** onNewWant()：从 Want 恢复状态，实现无缝续接 */
  restoreState(params: Record<string, Object>): boolean {
    const snap = params['continuation_snapshot'] as string | undefined;
    if (snap === undefined || snap.length === 0) {
      return false;
    }
    try {
      meetingContext.restore(snap);
      const id = (params['continuation_meeting_id'] as string) ?? '';
      auditLog.append('CONTINUATION_RESTORE', 'continuation', `会议 ${id} 状态已恢复，声纹授权需重新确认`);
      return true;
    } catch (e) {
      auditLog.append('CONTINUATION_RESTORE_FAIL', 'continuation', `${JSON.stringify(e)}`);
      return false;
    }
  }

  /** 是否携带接续状态 */
  isContinuationWant(params: Record<string, Object> | undefined): boolean {
    return params !== undefined && params['continuation_snapshot'] !== undefined;
  }
}

export const continuationManager: ContinuationManager = ContinuationManager.getInstance();
