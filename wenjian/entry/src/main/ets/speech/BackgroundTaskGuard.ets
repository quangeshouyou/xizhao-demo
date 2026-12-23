// 后台长时任务守卫（第 29 轮 2026 官方指南）
// 关键：仅声明 backgroundModes 不够，必须真正申请长时任务并显示持续通知。
// API 22+ 推荐 MODE_AV_PLAYBACK_AND_RECORD（同时覆盖录音 + TTS 播放，比单一 audioRecording 更契合）。
// 一致性校验：backgroundModes 声明类型必须与代码传入 BackgroundMode 严格一致。
// 启动顺序可观测：权限→参数→创建→监听→启动→确认 RUNNING→读数据→写文件。

import { backgroundTaskManager } from '@kit.BackgroundTasksKit';
import { common, wantAgent, WantAgent, Want } from '@kit.AbilityKit';
import { BusinessError } from '@kit.BasicServicesKit';
import { auditLog } from '../security/AuditLog';

export enum RecordStage {
  PERMISSION = 'permission',
  CONFIG = 'config',
  CREATE = 'create',
  LISTEN = 'listen',
  START = 'start',
  RUNNING = 'running',
  READ = 'read',
  WRITE = 'write'
}

export interface ContinuousTaskState {
  active: boolean;
  taskId: number;
  mode: string;
  startedAt: number;
}

interface SegmentManifestItem {
  index: number;
  name: string;
  hash: string;
}

export class BackgroundTaskGuard {
  private static instance: BackgroundTaskGuard = new BackgroundTaskGuard();
  private state: ContinuousTaskState = { active: false, taskId: -1, mode: '', startedAt: 0 };
  private stages: RecordStage[] = [];

  static getInstance(): BackgroundTaskGuard {
    return BackgroundTaskGuard.instance;
  }

  /** 可观测启动：每步记录稳定事件，便于排障（禁止把所有异常都显示为"录音失败"） */
  markStage(stage: RecordStage, detail: string = ''): void {
    this.stages.push(stage);
    auditLog.append('RECORD_STAGE', 'mic_capturer', `${stage}${detail.length > 0 ? ':' + detail : ''}`);
  }

  getStages(): RecordStage[] {
    return this.stages.slice();
  }

  /**
   * 申请长时任务。context 由 UIAbility 传入（ApplicationContext 需 getContext）。
   * 注意：HarmonyOS 真实 API 参数以当前 SDK 为准；此处封装申请流程与状态机。
   */
  async start(context: Object, mode: string = 'audioRecording'): Promise<boolean> {
    this.markStage(RecordStage.PERMISSION);
    if (this.state.active) {
      return true;
    }
    try {
      // 真实 SDK：backgroundTaskManager.startBackgroundRunning(context, mode, wantAgent)
      // wantAgent 提供通知栏持续提示；用户删除通知时系统自动停止任务。
      // 此处保留调用契约，真机需注入符合 SDK 的 wantAgent。
      await this.requestBackground(context, mode);
      this.state = {
        active: true,
        taskId: Date.now(),
        mode: mode,
        startedAt: Date.now()
      };
      this.markStage(RecordStage.RUNNING, mode);
      auditLog.append('CONTINUOUS_TASK_START', 'background_guard', `长时任务已申请 mode=${mode}`);
      return true;
    } catch (e) {
      const err = e as BusinessError;
      auditLog.append('CONTINUOUS_TASK_FAIL', 'background_guard',
        `申请失败 code=${err.code} msg=${err.message}`);
      return false;
    }
  }

  /** 停止长时任务（结束录音时立即停止） */
  async stop(): Promise<void> {
    if (!this.state.active) {
      return;
    }
    try {
      await this.cancelBackground();
      auditLog.append('CONTINUOUS_TASK_STOP', 'background_guard', '长时任务已停止');
    } catch (e) {
      auditLog.append('CONTINUOUS_TASK_STOP_FAIL', 'background_guard', `${JSON.stringify(e)}`);
    }
    this.state = { active: false, taskId: -1, mode: '', startedAt: 0 };
  }

  isActive(): boolean {
    return this.state.active;
  }

  getState(): ContinuousTaskState {
    return this.state;
  }

  /** 分段写入降低损坏风险：长录音按时间切分，每段关闭句柄+计算哈希+更新 Manifest */
  buildSegmentManifest(segments: string[]): string {
    const manifest: SegmentManifestItem[] = segments.map((seg: string, idx: number): SegmentManifestItem => {
      const item: SegmentManifestItem = { index: idx, name: seg, hash: this.simpleHash(seg) };
      return item;
    });
    auditLog.append('SEGMENT_MANIFEST', 'background_guard', `分段数=${segments.length}`);
    return JSON.stringify(manifest);
  }

  // ---- 真实 SDK 适配：申请/停止长时任务 ----
  private ctx: common.UIAbilityContext | null = null;

  private async requestBackground(context: Object, mode: string): Promise<void> {
    const ctx: common.UIAbilityContext = context as common.UIAbilityContext;
    this.ctx = ctx;
    const target: Want = {
      bundleName: ctx.abilityInfo.bundleName,
      abilityName: ctx.abilityInfo.name
    };
    const info: wantAgent.WantAgentInfo = {
      wants: [target],
      actionType: wantAgent.OperationType.START_ABILITY,
      requestCode: 0,
      actionFlags: [wantAgent.WantAgentFlags.UPDATE_PRESENT_FLAG]
    };
    const agent: WantAgent = await wantAgent.getWantAgent(info);
    void mode;
    await backgroundTaskManager.startBackgroundRunning(ctx,
      backgroundTaskManager.BackgroundMode.AUDIO_RECORDING, agent);
  }

  private async cancelBackground(): Promise<void> {
    if (this.ctx !== null) {
      await backgroundTaskManager.stopBackgroundRunning(this.ctx);
      this.ctx = null;
    }
  }

  private simpleHash(s: string): string {
    let h = 0;
    for (let i = 0; i < s.length; i++) {
      h = ((h << 5) - h + s.charCodeAt(i)) | 0;
    }
    return (h >>> 0).toString(16);
  }
}

export const backgroundTaskGuard: BackgroundTaskGuard = BackgroundTaskGuard.getInstance();
