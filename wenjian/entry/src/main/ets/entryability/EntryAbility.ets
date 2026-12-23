// 应用入口：初始化配置 / 仓库 / Agent 注册，恢复会议快照，加载首页，路由系统意图。
import { UIAbility, Want, AbilityConstant } from '@kit.AbilityKit';
import { window } from '@kit.ArkUI';
import { BusinessError } from '@kit.BasicServicesKit';
import { ApiConfig } from '../adapters/ApiConfig';
import { meetingRepo } from '../data/MeetingRepository';
import { knowledgeRepo } from '../data/KnowledgeRepository';
import { meetingContext } from '../agents/MeetingContext';
import { registerAllAgents } from '../agents/AgentRegistry';
import { executeMeetingIntent } from '../intents/MeetingIntents';
import { continuationManager } from '../continuation/ContinuationManager';
import { FileUtil } from '../common/FileUtil';
import { auditLog } from '../security/AuditLog';
import { syncQueue } from '../data/SyncQueue';
import { EncryptUtil } from '../data/EncryptUtil';
import { qcEngine } from '../qc/QcEngine';
import { QcSelfTest } from '../qc/QcSelfTest';
import { networkMonitor } from '../common/NetworkMonitor';
import { speechAdapter } from '../speech/SpeechAdapter';
import { CoreProbeResult } from '../speech/CoreSpeechEngine';
import { hilog } from '@kit.PerformanceAnalysisKit';
import { commandPermissions } from '../command/CommandPermissions';
import { ensureBuiltinCommands } from '../command/CommandActions';
import { presenceReporter } from '../common/PresenceReporter';
import { captureSettings } from '../common/CaptureSettings';
import { timeSync } from '../common/TimeSync';
import { stepReporter } from '../common/StepReporter';
import { eventBus, Topics } from '../common/EventBus';

const CORE_TAG: string = 'XZASR';
const CORE_LOG_DOMAIN: number = 0xD000;

export default class EntryAbility extends UIAbility {
  async onCreate(want: Want, launchParam: AbilityConstant.LaunchParam): Promise<void> {
    FileUtil.init(this.context);
    // 先初始化本地加密主密钥（AssetStore/兜底密钥元数据），再读取/解密任何敏感配置
    try {
      await EncryptUtil.init(this.context);
    } catch (e) {
      console.error(`[EntryAbility] EncryptUtil init failed: ${JSON.stringify(e)}`);
    }
    await ApiConfig.getInstance().init(this.context);
    ensureBuiltinCommands();
    await commandPermissions.ensure(this.context);
    await meetingRepo.init(this.context);
    // 态势上报器：加载/生成持久 device_id 与设备名（网络未配置时静默跳过）
    presenceReporter.ensureInit(this.context).catch((e: Object): void => {
      console.error(`[EntryAbility] presence init: ${JSON.stringify(e)}`);
    });
    // 全功能步骤上报器：加载离线队列并定时重试（身份复用 presence）
    stepReporter.init(this.context);
    // 采集增强设置：低端机性能模式 / EXIF 剥离（启动即加载，供采集与扫描读取）
    captureSettings.ensureInit(this.context).catch((e: Object): void => {
      console.error(`[EntryAbility] capture settings init: ${JSON.stringify(e)}`);
    });
    registerAllAgents();
    // 实时质控：加载规则（rawfile，失败回退内置常量）并运行规则自测（hilog tag XZQC）
    qcEngine.init(this.context);
    QcSelfTest.run();

    // 崩溃恢复：载入最近活动会议快照
    let restoredMeeting: boolean = false;
    try {
      const activeId: string = await meetingRepo.getActiveId();
      if (activeId.length > 0) {
        const snap: string = await meetingRepo.loadSnapshot(activeId);
        if (snap.length > 0) {
          meetingContext.restore(snap);
          qcEngine.restoreFromContext();
          restoredMeeting = true;
        }
      }
      // 无活动会议快照时也要恢复本机知识库，保证重启后资料仍在
      if (meetingContext.knowledge.length === 0) {
        meetingContext.knowledge = knowledgeRepo.loadSync();
      }
    } catch (e) {
      console.error(`[EntryAbility] restore error: ${JSON.stringify(e)}`);
    }
    // onCreate 为异步：页面可能已在快照恢复前完成首次挂载，恢复完成后广播一次让页面同步
    if (restoredMeeting) {
      eventBus.emit(Topics.CONTEXT_CHANGED, { restored: true, transcriptUpdated: true });
      eventBus.emit(Topics.CASE_CHANGED, {
        caseId: meetingContext.caseId,
        caseTitle: meetingContext.caseTitle,
        restored: true
      });
    }

    // 冷启动通过 Want 触发的意图（小艺 / 系统意图框架）与 onNewWant 共用分发
    this.dispatchWantIntent(want);

    // 端侧语音引擎真实探针（异步，不阻塞启动）：hilog tag XZASR 输出 canIUse/创建/离线 zh-CN
    this.probeCoreEngineOnStartup();
  }

  private probeCoreEngineOnStartup(): void {
    speechAdapter.probeCoreEngineDetail().then((r: CoreProbeResult): void => {
      hilog.info(CORE_LOG_DOMAIN, CORE_TAG,
        'startup probe canUse=%{public}s created=%{public}s ready=%{public}s zhOffline=%{public}s langs=%{public}s err=%{public}s',
        r.canUse ? 'true' : 'false', r.engineCreated ? 'true' : 'false', r.ready ? 'true' : 'false',
        r.supportsZhOffline ? 'true' : 'false', r.languages.join(','), r.error);
    }).catch((e: Error): void => {
      hilog.error(CORE_LOG_DOMAIN, CORE_TAG, 'startup probe failed: %{public}s', `${e}`);
    });
  }

  onWindowStageCreate(windowStage: window.WindowStage): void {
    windowStage.loadContent('pages/Index', (err: BusinessError): void => {
      if (err.code !== 0) {
        console.error(`[EntryAbility] loadContent failed: ${err.code} ${err.message}`);
      }
    });
  }

  onForeground(): void {
    console.info('[EntryAbility] onForeground');
    // 回到前台：启动网络监听与离线队列冲刷（注册网络恢复监听 + 到期重传）
    networkMonitor.start();
    syncQueue.start();
    // 前台每 10 秒心跳上报态势；轻提示组件恢复轮询由 PRESENCE_FOREGROUND 事件通知
    presenceReporter.start();
    // 回到前台立即尝试冲刷待上报步骤（仍有离线数据时）
    if (stepReporter.getQueueSize() > 0) {
      stepReporter.flushNow().catch((): void => { /* 静默 */ });
    }
    // 跨设备时间同步：前台启动立即 GET /time，之后每 5 分钟刷新
    timeSync.start();
  }

  onBackground(): void {
    // 退到后台：停止队列定时器并注销网络监听，避免后台无效冲刷
    timeSync.stop();
    syncQueue.stop();
    networkMonitor.stop();
    // 后台停止态势心跳（轻提示轮询同步停止）
    presenceReporter.stop();
    // 后台录音期间由长时任务保活；此处可写检查点，并立即落盘审计日志避免进程被杀丢失
    meetingContext.checkpoint('background');
    auditLog.flush();
  }

  /** 应用接续：当前设备保存完整会议状态，供目标设备无缝衔接（第 42 轮） */
  onContinue(wantParam: Record<string, Object>): number {
    const payload = continuationManager.saveState();
    const params: Map<string, Object> = continuationManager.toWantParams(payload);
    params.forEach((value: Object, key: string): void => {
      wantParam[key] = value;
    });
    // 0 表示允许迁移
    return 0;
  }

  /** 统一分发 Want 中的 insight_intent（onCreate 与 onNewWant 共用） */
  private dispatchWantIntent(want: Want): void {
    const params = want.parameters as Record<string, Object> | undefined;
    if (params === undefined) {
      return;
    }
    const name: string = (params['insightIntentName'] as string) ?? '';
    if (name.length > 0) {
      executeMeetingIntent(name, params).then((r): void => {
        console.info(`[EntryAbility] intent ${name}: ${r.code} ${r.message}`);
      }).catch((e: Error): void => {
        console.error(`[EntryAbility] intent ${name} failed: ${JSON.stringify(e)}`);
      });
    }
  }

  onNewWant(want: Want, launchParam: AbilityConstant.LaunchParam): void {
    const params = want.parameters as Record<string, Object> | undefined;
    if (params === undefined) {
      return;
    }
    // 应用接续恢复优先（第 42 轮）
    if (continuationManager.isContinuationWant(params)) {
      continuationManager.restoreState(params);
      return;
    }
    // 系统意图框架 / 小艺通过 Want 触发 insight_intent
    this.dispatchWantIntent(want);
  }

  onWindowStageDestroy(): void {
    console.info('[EntryAbility] onWindowStageDestroy');
  }

  onDestroy(): void {
    timeSync.stop();
    syncQueue.stop();
    networkMonitor.stop();
    presenceReporter.stop();
    auditLog.flush();
    console.info('[EntryAbility] onDestroy');
  }
}
