// 总控编排 Agent：任务分解、事件路由、状态机、自适应激活、冲突仲裁、检查点。
import { AgentMessage, Meeting, MeetingState, AgentDescriptor, AgentStatus, DomainType } from '../data/Models';
import { AgentBase } from './AgentBase';
import { agentBus } from './AgentBus';
import { meetingContext } from './MeetingContext';
import { eventBus, Topics } from '../common/EventBus';
import { meetingRepo } from '../data/MeetingRepository';
import { agentPolicy } from '../security/AgentPolicy';
import { auditLog } from '../security/AuditLog';
import { agentRepo } from '../agent/AgentRepository';
import { agentClient } from '../agent/AgentClient';
import { voicePrintEngine } from '../speech/VoicePrintEngine';
import { syncQueue } from '../data/SyncQueue';
import { qcEngine } from '../qc/QcEngine';
import { isInterrogationTemplate } from '../components/MeetingTemplateUtil';

function errText(e: Object): string {
  if (e instanceof Error) {
    return e.message.length > 0 ? e.message : e.name;
  }
  try {
    return JSON.stringify(e);
  } catch (err) {
    return 'unknown error';
  }
}

export class Orchestrator extends AgentBase {
  readonly id: string = 'orchestrator';
  readonly name: string = '总控编排Agent';

  private activeAgentIds: Set<string> = new Set();
  private snapshotTimer: number = -1;
  private static readonly SNAPSHOT_DEBOUNCE_MS: number = 1500;
  /** 按会议递增的同步修订号（每次回传+1，联网合并去重用） */
  private syncRevisionByMeeting: Map<string, number> = new Map<string, number>();

  async handle(msg: AgentMessage): Promise<void> {
    switch (msg.type) {
      case Topics.MEETING_START:
        await this.onMeetingStart(msg);
        break;
      case Topics.MEETING_STOP:
        await this.onMeetingStop(msg);
        break;
      case Topics.MEETING_PAUSE:
        meetingContext.setState(MeetingState.PAUSED);
        this.deactivateCognitiveAgents();
        eventBus.emit(Topics.CONTEXT_CHANGED, { state: MeetingState.PAUSED });
        break;
      case Topics.MEETING_RESUME:
        meetingContext.setState(MeetingState.RECORDING);
        this.activateAgent('perception');
        this.activateAgent('transcriber');
        this.activateAgent('diarization');
        this.activateAgent('voiceprint');
        this.issueSessionTokens();
        eventBus.emit(Topics.CONTEXT_CHANGED, { state: MeetingState.RECORDING });
        break;
      case Topics.MEETING_FINALIZE:
        await this.onFinalize(msg);
        break;
      case Topics.QA_ALERT:
        await this.onQaAlert(msg);
        break;
      case Topics.CHUNK_READY:
      case 'chunk.notify':
      case Topics.SUMMARY_READY:
        this.onChunkReady();
        break;
      default:
        break;
    }
  }

  private async onMeetingStart(msg: AgentMessage): Promise<void> {
    const title = (msg.payload['title'] as string) ?? '新会议';
    const domain = ((msg.payload['domain'] as string) ?? 'general') as DomainType;
    meetingContext.startMeeting(title, domain);
    const template: string = (msg.payload['meetingTemplate'] as string) ?? '';
    if (template.length > 0) {
      meetingContext.meetingTemplate = template;
    }
    const payloadCaseId: string = (msg.payload['caseId'] as string) ?? '';
    if (payloadCaseId.length > 0) {
      meetingContext.caseId = payloadCaseId;
      meetingContext.caseTitle = (msg.payload['caseTitle'] as string) ?? '';
    }
    // 广播案件切换：页面层（会议/纪要/知识库）同步刷新各自案件缓存
    eventBus.emit(Topics.CASE_CHANGED, {
      caseId: meetingContext.caseId,
      caseTitle: meetingContext.caseTitle
    });
    // 新会议清空声纹在线聚类/注册样本，避免沿用上一场会议的说话人序号与身份
    voicePrintEngine.reset();
    // 新会议按当前模板过滤质控规则并重置实时质控会话状态（告警、窗口计数、首末段规则状态）
    qcEngine.setTemplate(meetingContext.meetingTemplate);
    qcEngine.reset();
    const m = meetingContext.meeting;
    if (m !== null) {
      await meetingRepo.upsertMeeting({
        id: m.id, title: m.title, createdAt: m.createdAt, durationMs: 0
      });
    }
    meetingContext.setState(MeetingState.PREPARING);
    // 2026：为各 Agent 签发短命窄域凭证（5 分钟，到期需续签），禁止自签长期权限
    agentPolicy.registerBuiltinTools();
    this.issueSessionTokens();
    auditLog.appendDecision('orchestrator', '会议启动',
      '按最小必要为 Agent 签发 5 分钟窄域凭证', [m !== null ? m.id : '']);
    // 准备期：只激活感知相关；转写/分离在引擎启动前激活，避免首个识别结果被拒
    this.activateAgent('perception');
    this.activateAgent('voiceprint');
    this.activateAgent('transcriber');
    this.activateAgent('diarization');
    // 异步准备引擎后进入录音
    await this.prepareEngines();
    meetingContext.setState(MeetingState.RECORDING);
    // 会议开始即激活认知 Agent，首段内容不因激活滞后而丢失
    this.activateCognitiveAgents();
    // 会议开始防抖快照，崩溃后可恢复
    this.scheduleSnapshot();
    eventBus.emit(Topics.CONTEXT_CHANGED, { state: MeetingState.RECORDING });
  }

  /** 签发/续签会话短命凭证（5 分钟），长会议中随分段到达滚动续签 */
  private issueSessionTokens(): void {
    agentPolicy.issueToken('transcriber', ['asr', 'hotwords']);
    agentPolicy.issueToken('summary', ['llm', 'rag']);
    agentPolicy.issueToken('delivery', ['export']);
    agentPolicy.issueToken('interaction', ['qa', 'tool:meeting_search']);
  }

  private async prepareEngines(): Promise<void> {
    const msg = agentBus.createMessage('orchestrator', 'perception', 'engine.prepare', {});
    try {
      await agentBus.dispatch(msg);
    } catch (e) {
      auditLog.append('ENGINE_PREPARE_FAILED', 'orchestrator', errText(e as Object));
      eventBus.emit(Topics.QA_ALERT, { agentId: 'perception', error: errText(e as Object) });
    }
  }

  private async onMeetingStop(msg: AgentMessage): Promise<void> {
    // 会议结束前完成会末质控判定（七何/笔录核对/权利义务等）
    qcEngine.evaluateFinal();
    meetingContext.setState(MeetingState.FINALIZING);
    this.deactivateCognitiveAgents();
    meetingContext.checkpoint('meeting_stop');
    this.cancelScheduledSnapshot();
    // 更新历史列表元信息（时长）并写回黑板会议对象，保证纪要统计/历史回看时长一致
    const m = meetingContext.meeting;
    if (m !== null) {
      const dur: number = Math.max(0, Date.now() - m.createdAt);
      m.durationMs = dur;
      m.state = MeetingState.FINALIZING;
      await meetingRepo.upsertMeeting({
        id: m.id, title: m.title, createdAt: m.createdAt, durationMs: dur
      });
    }
    await this.persistSnapshot();
  }

  /** 写加密快照，供崩溃恢复 */
  private async persistSnapshot(): Promise<void> {
    const id: string = meetingContext.meeting?.id ?? '';
    if (id.length > 0) {
      try {
        await meetingRepo.saveSnapshot(id, meetingContext.snapshot());
      } catch (e) {
        console.error(`[Orchestrator] persist snapshot failed: ${errText(e as Object)}`);
      }
    }
  }

  /** 分段/摘要后可恢复的防抖存档 */
  private scheduleSnapshot(): void {
    if (this.snapshotTimer >= 0) {
      return;
    }
    this.snapshotTimer = setTimeout((): void => {
      this.snapshotTimer = -1;
      const id: string = meetingContext.meeting?.id ?? '';
      if (id.length > 0) {
        this.persistSnapshot();
      }
    }, Orchestrator.SNAPSHOT_DEBOUNCE_MS);
  }

  private cancelScheduledSnapshot(): void {
    if (this.snapshotTimer >= 0) {
      clearTimeout(this.snapshotTimer);
      this.snapshotTimer = -1;
    }
  }

  private async onFinalize(msg: AgentMessage): Promise<void> {
    // 生成纪要前确保会末质控规则已判定（幂等）
    qcEngine.evaluateFinal();
    // 结束会议时认知 Agent 已被停用，生成纪要前重新激活，保证路由不被拒绝
    this.activateCognitiveAgents();
    // 生成纪要前检查过期摘要，补摘交给 Summary Agent
    const stale = meetingContext.staleChunks();
    if (stale.length > 0) {
      try {
        const r = agentBus.createMessage('orchestrator', 'summary', 'summary.refresh', { chunkIds: stale as Object });
        await agentBus.dispatch(r);
      } catch (e) {
        console.error(`[Orchestrator] summary.refresh failed: ${errText(e as Object)}`);
      }
    }
    // 先由 Summary Agent 生成结构化纪要（MINUTES_READY 会驱动总结/导出 Agent）
    try {
      const sum = agentBus.createMessage('orchestrator', 'summary', Topics.MINUTES_FINALIZE, {});
      await agentBus.dispatch(sum);
    } catch (e) {
      console.error(`[Orchestrator] finalize summary failed: ${errText(e as Object)}`);
      eventBus.emit(Topics.QA_ALERT, { agentId: 'summary', error: errText(e as Object) });
    }
    await this.persistSnapshot();
    // 再让交付 Agent 渲染 Markdown（含 AIGC 标识）
    try {
      const m = agentBus.createMessage('orchestrator', 'delivery', Topics.MINUTES_FINALIZE, {});
      await agentBus.dispatch(m);
    } catch (e) {
      console.error(`[Orchestrator] delivery failed: ${errText(e as Object)}`);
    }
    // 纪要生成后把会议转写与纪要回传桌面犀照，双端共享同一份记忆
    await this.syncMeetingToXizhao();
  }

  /** 把当前会议（转写+纪要）回传桌面犀照；失败/未配置/网络错时进入离线队列，不影响本地交付 */
  private async syncMeetingToXizhao(): Promise<void> {
    const m = meetingContext.meeting;
    if (m === null) {
      return;
    }
    const payload: Record<string, Object> = this.buildMeetingSyncPayload(m);
    if (!agentRepo.isConfigured()) {
      try {
        await syncQueue.enqueue('meeting_sync', payload);
        console.info(`[Orchestrator] meeting sync queued (not configured): ${m.id}`);
      } catch (e) {
        console.error(`[Orchestrator] meeting enqueue failed: ${errText(e as Object)}`);
      }
      return;
    }
    try {
      const ok: boolean = await agentClient.syncMeeting(agentRepo.getConfig(), payload);
      if (ok) {
        // 成功回传后清理同会议的历史队列项
        await syncQueue.removeByField('meeting_sync', 'meeting_id', m.id);
      } else {
        await syncQueue.enqueue('meeting_sync', payload);
        console.error(`[Orchestrator] meeting sync rejected, queued offline: ${m.id}`);
      }
    } catch (e) {
      console.error(`[Orchestrator] meeting sync failed, queued offline: ${errText(e as Object)}`);
      try {
        await syncQueue.enqueue('meeting_sync', payload);
      } catch (e2) {
        console.error(`[Orchestrator] meeting enqueue failed: ${errText(e2 as Object)}`);
      }
    }
  }

  private buildMeetingSyncPayload(m: Meeting): Record<string, Object> {
    const utterList: Record<string, Object>[] = [];
    // captures：汇总本场会议用过的采集段（capture_id/engine），供联网合并按段对齐
    const captures: Record<string, Object>[] = [];
    const captureSeen: Set<string> = new Set<string>();
    for (const u of meetingContext.utterances) {
      const capId: string = u.captureId ?? '';
      const eng: string = u.engine ?? '';
      const conf: number | undefined = u.confidence;
      const rec: Record<string, Object> = {
        'id': u.utteranceId,
        'speaker': u.speakerIndex,
        'text': u.displayText.length > 0 ? u.displayText : u.machineText,
        'ms': u.startTimeMs,
        'is_final': u.isFinal,
        'capture_id': capId,
        'engine': eng,
        'start_ms': u.startTimeMs,
        'end_ms': u.endTimeMs,
        'revision': u.revision,
        'confidence': (conf !== undefined ? conf : null) as Object
      };
      utterList.push(rec);
      const key: string = `${capId}|${eng}`;
      if ((capId.length > 0 || eng.length > 0) && !captureSeen.has(key)) {
        captureSeen.add(key);
        captures.push({ 'capture_id': capId, 'engine': eng });
      }
    }
    const prevRev: number = this.syncRevisionByMeeting.get(m.id) ?? 0;
    const syncRevision: number = prevRev + 1;
    this.syncRevisionByMeeting.set(m.id, syncRevision);
    const tpl: string = meetingContext.meetingTemplate;
    const kind: string = isInterrogationTemplate(tpl) ? 'interrogation' : 'meeting';
    const payload: Record<string, Object> = {
      'meeting_id': m.id,
      'title': m.title,
      'case_id': meetingContext.caseId,
      'kind': kind,
      'template': tpl,
      'status': 'completed',
      'complete': true,
      'sync_revision': syncRevision,
      'captures': captures as Object,
      'created_at': m.createdAt,
      'duration_ms': Date.now() - m.createdAt,
      'officerSpeakers': qcEngine.getOfficerSpeakers() as Object,
      'utterances': utterList as Object,
      'qc_alerts': qcEngine.exportAlerts() as Object
    };
    const minutes = meetingContext.minutes;
    if (minutes !== null) {
      const mn: Record<string, Object> = {
        'overview': minutes.overview,
        'topics': minutes.topics as Object,
        'decisions': minutes.decisions as Object,
        'actions': minutes.actionItems as Object,
        'source': minutes.source,
        'generated_at': minutes.generatedAt
      };
      payload['minutes'] = mn;
    }
    return payload;
  }

  private async onQaAlert(msg: AgentMessage): Promise<void> {
    // 冲突消解：规则 → 加权投票 → 人工升级
    const agentId = (msg.payload['agentId'] as string) ?? '';
    const err: string = (msg.payload['error'] as string) ?? '';
    // 熔断：连续错误/超时的 Agent 暂停
    const status = agentBus.getAgentStatus().find((d: AgentDescriptor) => d.id === agentId);
    if ((status !== undefined && status.status === AgentStatus.ERROR) ||
      err.indexOf('AGENT_TIMEOUT') >= 0) {
      this.deactivateAgent(agentId);
      eventBus.emit(Topics.CONTEXT_CHANGED, { warning: `${agentId} 已熔断` });
    }
  }

  private activateAgent(id: string): void {
    this.activeAgentIds.add(id);
    agentBus.setActive(id, true);
    agentBus.setAgentStatus(id, AgentStatus.IDLE);
  }

  private deactivateAgent(id: string): void {
    this.activeAgentIds.delete(id);
    agentBus.setActive(id, false);
    agentBus.setAgentStatus(id, AgentStatus.WAITING);
  }

  private activateCognitiveAgents(): void {
    ['summary', 'action', 'mindmap', 'critic'].forEach((id: string) => this.activateAgent(id));
  }

  private deactivateCognitiveAgents(): void {
    ['summary', 'action', 'mindmap', 'critic'].forEach((id: string) => this.deactivateAgent(id));
  }

  /** 分段确认后自适应激活认知 Agent（省 token / 低延迟）并防抖存档 */
  onChunkReady(): void {
    if (meetingContext.meeting?.state === MeetingState.PAUSED) {
      return;
    }
    // 长会议滚动续签短命凭证，避免 5 分钟后工具/摘要调用被策略拒绝
    this.issueSessionTokens();
    this.activateCognitiveAgents();
    this.scheduleSnapshot();
  }
}
