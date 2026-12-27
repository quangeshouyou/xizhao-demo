// 黑板（Blackboard）：单一事实源。所有 Agent 读写此共享上下文。
// 关键节点写检查点快照，崩溃可恢复、结果可复现、支持回放。

import {
  Meeting, MeetingState, UtteranceBlock, ChunkSummary, ActionItemDraft,
  MeetingMinutes, TopicSection, DecisionItem, MindNode, GraphDelta, KnowledgeFragment, UserInteraction,
  VoicePrint, SpeakerIdentity, Storyboard, MeetingNature, DomainType, MeetingImage
} from '../data/Models';
import { eventBus, Topics } from '../common/EventBus';
import { TextDedup } from '../common/TextDedup';
import { QcAlert } from '../qc/QcTypes';
import { knowledgeRepo } from '../data/KnowledgeRepository';

interface Checkpoint {
  label: string;
  timestamp: number;
  utteranceCount: number;
  summaryCount: number;
  graphNodeCount: number;
  state: MeetingState;
}

export class MeetingContext {
  private static instance: MeetingContext = new MeetingContext();

  meeting: Meeting | null = null;
  utterances: UtteranceBlock[] = [];
  summaries: ChunkSummary[] = [];
  actionItems: ActionItemDraft[] = [];
  minutes: MeetingMinutes | null = null;
  manualPoints: string[] = [];
  finalSummary: string = '';
  gapAnalysis: string[] = [];
  remindersScheduled: number = 0;
  mediaImages: MeetingImage[] = [];
  exportFiles: string[] = [];
  graphNodes: MindNode[] = [];
  knowledge: KnowledgeFragment[] = [];
  interactions: UserInteraction[] = [];
  voicePrints: VoicePrint[] = [];
  speakerIdentities: Map<number, SpeakerIdentity> = new Map();
  storyboard: Storyboard | null = null;
  meetingNature: MeetingNature = 'general';
  /** 会议模板（general/review/client_visit 等，由会议模板工具写入） */
  meetingTemplate: string = 'general';
  /** 最终纪要是否已生成：生成后实时重建不得覆盖最终 topics/decisions */
  minutesFinalized: boolean = false;
  /** 会议关联的案件（案情会议回传犀照后写入案件时间线） */
  caseId: string = '';
  caseTitle: string = '';
  /** 质控告警快照（由 QcEngine 同步写入，随会议快照持久化，历史回看可恢复） */
  qcAlerts: QcAlert[] = [];

  private checkpoints: Checkpoint[] = [];

  static getInstance(): MeetingContext {
    return MeetingContext.instance;
  }

  startMeeting(title: string, domain: DomainType): Meeting {
    const m: Meeting = {
      id: `meeting_${Date.now()}`,
      title: title,
      createdAt: Date.now(),
      durationMs: 0,
      domain: domain,
      hotWords: [],
      speakerNames: {},
      cloudConsent: false,
      state: MeetingState.PREPARING
    };
    this.meeting = m;
    this.utterances = [];
    this.summaries = [];
    this.actionItems = [];
    this.minutes = null;
    this.manualPoints = [];
    this.finalSummary = '';
    this.gapAnalysis = [];
    this.remindersScheduled = 0;
    this.mediaImages = [];
    this.exportFiles = [];
    this.graphNodes = [];
    // 新会议保留本机知识库（用户上传的资料/大屏识别片段跨会议可复用）
    this.knowledge = knowledgeRepo.loadSync();
    this.interactions = [];
    this.storyboard = null;
    this.voicePrints = [];
    this.speakerIdentities = new Map();
    this.meetingNature = 'general';
    this.meetingTemplate = 'general';
    this.minutesFinalized = false;
    this.caseId = '';
    this.caseTitle = '';
    this.qcAlerts = [];
    this.checkpoints = [];
    this.checkpoint('meeting_start');
    return m;
  }

  setState(state: MeetingState): void {
    if (this.meeting !== null) {
      this.meeting.state = state;
      if (state === MeetingState.RECORDING) {
        this.checkpoint('recording_start');
      } else if (state === MeetingState.DELIVERED) {
        this.checkpoint('delivered');
      }
    }
  }

  addUtterance(block: UtteranceBlock): void {
    // utteranceId + revision 整段替换（保护用户修订）
    const idx = this.utterances.findIndex((u: UtteranceBlock) => u.utteranceId === block.utteranceId);
    if (idx >= 0) {
      const old: UtteranceBlock = this.utterances[idx];
      // 编辑保护：用户改过的段落，任何非用户编辑（partial/final/机器修订）都不得覆盖
      if (old.userEdited && !block.userEdited) {
        return;
      }
      const changed: boolean = old.displayText !== block.displayText ||
        old.machineText !== block.machineText ||
        old.speakerIndex !== block.speakerIndex ||
        old.isFinal !== block.isFinal;
      if (changed) {
        // 文本/说话人变更时 revision 必须严格递增，避免摘要误判为最新
        block.revision = Math.max(old.revision + 1, block.revision);
      } else if (block.revision < old.revision) {
        block.revision = old.revision;
      }
      this.utterances[idx] = block;
    } else {
      if (block.revision <= 0) {
        block.revision = 1;
      }
      this.utterances.push(block);
    }
  }

  /** 写入最终纪要并锁定，后续实时重建不再覆盖 */
  setFinalMinutes(minutes: MeetingMinutes): void {
    this.minutes = minutes;
    this.minutesFinalized = true;
  }

  /** 判断是否已生成最终纪要（兼容旧快照：source 非 live 视为最终纪要） */
  isMinutesFinalized(): boolean {
    if (this.minutesFinalized) {
      return true;
    }
    return this.minutes !== null && this.minutes.source !== 'live';
  }

  ensureLiveMinutes(): MeetingMinutes {
    if (this.minutes === null) {
      this.minutes = {
        meetingId: this.meeting?.id ?? '',
        overview: '', topics: [], decisions: [], actionItems: [],
        generatedAt: Date.now(), source: 'live', version: 1
      };
    }
    return this.minutes;
  }

  addManualPoint(text: string): void {
    if (text.trim().length === 0) {
      return;
    }
    this.manualPoints.push(text.trim());
    this.rebuildLiveMinutes();
  }

  /** 每段摘要/待办变更后增量重建纪要，供页面实时刷新 */
  rebuildLiveMinutes(): void {
    // 最终纪要生成后不得被实时重建覆盖 topics/decisions/actionItems
    if (this.isMinutesFinalized()) {
      return;
    }
    const m: MeetingMinutes = this.ensureLiveMinutes();
    const topics: TopicSection[] = [];
    const topicIndex: Map<string, number> = new Map<string, number>();
    for (const s of this.summaries) {
      const key: string = TextDedup.norm(s.topic);
      const at: number | undefined = topicIndex.get(key);
      if (at === undefined) {
        topicIndex.set(key, topics.length);
        topics.push({ title: s.topic, keyPoints: TextDedup.unique(s.keyPoints), sourceChunkIds: [s.chunkId] });
      } else {
        topics[at].keyPoints = TextDedup.unique(topics[at].keyPoints.concat(s.keyPoints));
        if (topics[at].sourceChunkIds.indexOf(s.chunkId) < 0) {
          topics[at].sourceChunkIds.push(s.chunkId);
        }
      }
    }
    if (this.manualPoints.length > 0) {
      topics.push({ title: '用户补充', keyPoints: TextDedup.unique(this.manualPoints), sourceChunkIds: [] });
    }
    // 用归一化 key 集合去重（O(n)），替代两两 similar 的 O(n²) 扫描；
    // 长会议摘要条数多时这是每段刷新最贵的部分，是卡顿主因之一。
    const decisions: DecisionItem[] = [];
    const decisionKeys: Set<string> = new Set<string>();
    for (const s of this.summaries) {
      for (const d of s.decisions) {
        const k: string = TextDedup.norm(d);
        if (k.length > 0 && !decisionKeys.has(k)) {
          decisionKeys.add(k);
          decisions.push({ text: d, sourceUtteranceIds: [s.chunkId] });
        }
      }
    }
    m.topics = topics;
    m.decisions = decisions;
    const actionItems: ActionItemDraft[] = [];
    const actionKeys: Set<string> = new Set<string>();
    for (const a of this.actionItems) {
      const k: string = TextDedup.norm(a.description);
      if (!actionKeys.has(k)) {
        actionKeys.add(k);
        actionItems.push(a);
      }
    }
    m.actionItems = actionItems;
    const points: string[] = [];
    const start: number = Math.max(0, this.summaries.length - 3);
    for (let i: number = start; i < this.summaries.length; i++) {
      for (const k of this.summaries[i].keyPoints.slice(0, 2)) {
        points.push(k);
      }
    }
    const uniq: string[] = TextDedup.unique(points);
    m.overview = uniq.length > 0 ? uniq.join('；') : `已记录 ${this.summaries.length} 段发言`;
    m.generatedAt = Date.now();
    m.version += 1;
    eventBus.emit(Topics.MINUTES_UPDATED, { version: m.version, topics: m.topics.length });
  }

  addSummary(summary: ChunkSummary): void {
    const idx = this.summaries.findIndex((s: ChunkSummary) => s.chunkId === summary.chunkId);
    if (idx >= 0) {
      this.summaries[idx] = summary;
    } else {
      this.summaries.push(summary);
    }
  }

  /** 扫描过期摘要（textRevision 落后于文本），返回需重摘的 chunkId */
  staleChunks(): string[] {
    const stale: string[] = [];
    for (const s of this.summaries) {
      const chunk = this.utterances.find((u: UtteranceBlock) => u.utteranceId === s.chunkId);
      if (chunk !== undefined && s.textRevision < chunk.revision) {
        stale.push(s.chunkId);
      }
    }
    return stale;
  }

  applyGraphDelta(delta: GraphDelta): void {
    const removeIds: Set<string> = new Set<string>();
    for (const m of delta.merged) {
      const target = this.graphNodes.find((n: MindNode) => n.id === m.targetId);
      if (target === undefined) {
        // target 不存在时不得删除源节点，避免整片节点凭空丢失
        continue;
      }
      for (const sid of m.sourceIds) {
        if (sid === target.id) {
          continue;
        }
        const src = this.graphNodes.find((n: MindNode) => n.id === sid);
        if (src !== undefined) {
          // 合并来源并去重：引擎侧可能已把来源并入 target，避免重复追加
          const mergedSources: string[] = [];
          for (const s of target.sources.concat(src.sources)) {
            if (s.length > 0 && mergedSources.indexOf(s) < 0) {
              mergedSources.push(s);
            }
          }
          target.sources = mergedSources;
          removeIds.add(sid);
        }
      }
    }
    for (const n of delta.added) {
      if (!this.graphNodes.some((x: MindNode) => x.id === n.id)) {
        this.graphNodes.push(n);
      }
    }
    for (const id of delta.removedIds) {
      removeIds.add(id);
    }
    if (removeIds.size > 0) {
      this.graphNodes = this.graphNodes.filter((n: MindNode) => !removeIds.has(n.id));
    }
    eventBus.emit(Topics.GRAPH_DELTA, { count: delta.added.length });
  }

  /** 合并多场历史会议快照为一场，用于整体理解与重新生成纪要 */
  mergeSnapshots(snaps: string[]): void {
    this.startMeeting(`合并会议 · ${snaps.length} 场`, 'general');
    let speakerBase: number = 0;
    const actionKeys: Set<string> = new Set<string>();
    for (let si: number = 0; si < snaps.length; si++) {
      const snapText: string = snaps[si];
      const prefix: string = `m${si}_`;
      try {
        const obj: Record<string, Object> = JSON.parse(snapText) as Record<string, Object>;
        // 会议前缀：避免不同会议 utteranceId / chunkId 冲突
        const uttMap: Map<string, string> = new Map<string, string>();
        const chunkMap: Map<string, string> = new Map<string, string>();
        const utts: UtteranceBlock[] = (obj['utterances'] as UtteranceBlock[]) ?? [];
        for (const u of utts) {
          const newId: string = prefix + u.utteranceId;
          uttMap.set(u.utteranceId, newId);
          const copied: UtteranceBlock = {
            utteranceId: newId, speakerIndex: u.speakerIndex + speakerBase,
            revision: u.revision, machineText: u.machineText, displayText: u.displayText,
            userEdited: u.userEdited, isFinal: u.isFinal,
            startTimeMs: u.startTimeMs, endTimeMs: u.endTimeMs, language: u.language
          };
          if (u.captureId !== undefined) {
            copied.captureId = u.captureId;
          }
          if (u.engine !== undefined) {
            copied.engine = u.engine;
          }
          if (u.confidence !== undefined) {
            copied.confidence = u.confidence;
          }
          this.utterances.push(copied);
        }
        // speakerNames 随说话人索引重映射写入合并会议
        const srcMeeting: Meeting | null = (obj['meeting'] as Meeting | undefined) ?? null;
        if (srcMeeting !== null && this.meeting !== null && srcMeeting.speakerNames !== undefined) {
          const names: Record<number, string> = srcMeeting.speakerNames;
          for (const key of Object.keys(names)) {
            const oldIdx: number = Number(key);
            if (!isNaN(oldIdx)) {
              this.meeting.speakerNames[oldIdx + speakerBase] = names[Number(key)];
            }
          }
        }
        const sums: ChunkSummary[] = (obj['summaries'] as ChunkSummary[]) ?? [];
        for (const sm of sums) {
          const newChunkId: string = prefix + sm.chunkId;
          chunkMap.set(sm.chunkId, newChunkId);
          const mappedActions: ActionItemDraft[] = (sm.actionItems ?? []).map((a: ActionItemDraft): ActionItemDraft => ({
            description: a.description,
            ownerName: a.ownerName,
            dueText: a.dueText,
            confidence: a.confidence,
            sourceUtteranceIds: [newChunkId]
          }));
          this.summaries.push({
            chunkId: newChunkId,
            textRevision: sm.textRevision,
            topic: sm.topic,
            keyPoints: sm.keyPoints ?? [],
            decisions: sm.decisions ?? [],
            actionItems: mappedActions
          });
        }
        const acts: ActionItemDraft[] = (obj['actionItems'] as ActionItemDraft[]) ?? [];
        for (const a of acts) {
          const key: string = `${TextDedup.norm(a.description)}|${TextDedup.norm(a.ownerName)}|${TextDedup.norm(a.dueText)}`;
          if (actionKeys.has(key)) {
            continue;
          }
          actionKeys.add(key);
          const mappedSources: string[] = [];
          for (const sid of (a.sourceUtteranceIds ?? [])) {
            const cm: string | undefined = chunkMap.get(sid);
            const um: string | undefined = uttMap.get(sid);
            const mapped: string = cm ?? um ?? (prefix + sid);
            if (mappedSources.indexOf(mapped) < 0) {
              mappedSources.push(mapped);
            }
          }
          this.actionItems.push({
            description: a.description,
            ownerName: a.ownerName,
            dueText: a.dueText,
            confidence: a.confidence,
            sourceUtteranceIds: mappedSources
          });
        }
        const imgs: MeetingImage[] = (obj['mediaImages'] as MeetingImage[]) ?? [];
        for (const im of imgs) {
          this.addImage(im.path, im.caption);
        }
      } catch (e) {
        console.error(`[Context] merge error: ${JSON.stringify(e)}`);
      }
      speakerBase += 10;
    }
    this.finalSummary = '';
    this.minutes = null;
    this.minutesFinalized = false;
    this.rebuildLiveMinutes();
    this.checkpoint('merged');
  }

  /** 记录一张会议配图/截图（去重、限量），导出报告附图用 */
  addImage(path: string, caption: string): void {
    if (path.length === 0) {
      return;
    }
    if (this.mediaImages.some((x: MeetingImage): boolean => x.path === path)) {
      return;
    }
    this.mediaImages.push({ path: path, caption: caption, at: Date.now() });
    if (this.mediaImages.length > 24) {
      this.mediaImages.splice(0, this.mediaImages.length - 24);
    }
  }

  addKnowledge(frag: KnowledgeFragment): void {
    // 同 id 不重复追加，避免重放/重试造成重复条目
    const idx: number = this.knowledge.findIndex((k: KnowledgeFragment): boolean => k.id === frag.id);
    if (idx >= 0) {
      this.knowledge[idx] = frag;
    } else {
      this.knowledge.push(frag);
    }
    if (this.knowledge.length > 500) {
      this.knowledge.splice(0, 100);
    }
    knowledgeRepo.saveSync(this.knowledge);
  }

  /** 修改某条知识片段内容（同时落盘），成功返回 true */
  updateKnowledge(id: string, content: string): boolean {
    const text: string = content.trim();
    if (text.length === 0) {
      return false;
    }
    const idx: number = this.knowledge.findIndex((k: KnowledgeFragment): boolean => k.id === id);
    if (idx < 0) {
      return false;
    }
    this.knowledge[idx].content = text;
    knowledgeRepo.saveSync(this.knowledge);
    return true;
  }

  /** 删除某条知识片段（同时落盘），成功返回 true */
  removeKnowledge(id: string): boolean {
    const before: number = this.knowledge.length;
    this.knowledge = this.knowledge.filter((k: KnowledgeFragment): boolean => k.id !== id);
    if (this.knowledge.length === before) {
      return false;
    }
    knowledgeRepo.saveSync(this.knowledge);
    return true;
  }

  addInteraction(i: UserInteraction): void {
    this.interactions.push(i);
  }

  assignSpeaker(index: number, name: string): void {
    if (this.meeting !== null) {
      this.meeting.speakerNames[index] = name;
      // 全局批量改名：所有该 index 的段落 display 用映射后的名字
      eventBus.emit(Topics.SPEAKER_CHANGE, { index: index, name: name });
    }
  }

  speakerName(index: number): string {
    if (this.meeting !== null) {
      const n = this.meeting.speakerNames[index];
      if (n !== undefined) {
        return n;
      }
    }
    return `说话人 ${index}`;
  }

  checkpoint(label: string): void {
    this.checkpoints.push({
      label: label,
      timestamp: Date.now(),
      utteranceCount: this.utterances.length,
      summaryCount: this.summaries.length,
      graphNodeCount: this.graphNodes.length,
      state: this.meeting?.state ?? MeetingState.IDLE
    });
    if (this.checkpoints.length > 100) {
      this.checkpoints.splice(0, 20);
    }
  }

  getCheckpoints(): Checkpoint[] {
    return this.checkpoints.slice();
  }

  /** 快照序列化（用于崩溃恢复 / 历史会议回看）：含最终纪要、缺口与提醒状态 */
  snapshot(): string {
    return JSON.stringify({
      meeting: this.meeting,
      utterances: this.utterances,
      summaries: this.summaries,
      actionItems: this.actionItems,
      manualPoints: this.manualPoints,
      graphNodes: this.graphNodes,
      knowledge: this.knowledge,
      interactions: this.interactions,
      voicePrints: this.voicePrints,
      meetingNature: this.meetingNature,
      meetingTemplate: this.meetingTemplate,
      minutesFinalized: this.isMinutesFinalized(),
      caseId: this.caseId,
      caseTitle: this.caseTitle,
      qcAlerts: this.qcAlerts,
      minutes: this.minutes,
      finalSummary: this.finalSummary,
      gapAnalysis: this.gapAnalysis,
      remindersScheduled: this.remindersScheduled,
      mediaImages: this.mediaImages,
      exportFiles: this.exportFiles
    });
  }

  restore(json: string): void {
    try {
      const obj: Record<string, Object> = JSON.parse(json) as Record<string, Object>;
      this.meeting = (obj['meeting'] as Meeting) ?? null;
      this.utterances = (obj['utterances'] as UtteranceBlock[]) ?? [];
      this.summaries = (obj['summaries'] as ChunkSummary[]) ?? [];
      this.actionItems = (obj['actionItems'] as ActionItemDraft[]) ?? [];
      this.graphNodes = (obj['graphNodes'] as MindNode[]) ?? [];
      const snapKnowledge: KnowledgeFragment[] = (obj['knowledge'] as KnowledgeFragment[]) ?? [];
      // 历史快照与全局知识库合并去重，既保留该场会议资料，也不丢本机知识库
      this.knowledge = knowledgeRepo.merge(snapKnowledge, knowledgeRepo.loadSync());
      knowledgeRepo.saveSync(this.knowledge);
      this.interactions = (obj['interactions'] as UserInteraction[]) ?? [];
      this.voicePrints = (obj['voicePrints'] as VoicePrint[]) ?? [];
      // 恢复历史会议时重置匿名聚类状态由上层按需处理；声纹样本仅随快照回放，不写入当前身份表
      this.meetingNature = (obj['meetingNature'] as MeetingNature) ?? 'general';
      // 旧快照无 meetingTemplate 字段时保留空串：质控按“无模板=启用全部规则”兼容旧数据
      this.meetingTemplate = (obj['meetingTemplate'] as string) ?? '';
      this.caseId = (obj['caseId'] as string) ?? '';
      this.caseTitle = (obj['caseTitle'] as string) ?? '';
      this.qcAlerts = (obj['qcAlerts'] as QcAlert[]) ?? [];
      this.minutes = (obj['minutes'] as MeetingMinutes) ?? null;
      this.minutesFinalized = (obj['minutesFinalized'] as boolean) ?? false;
      if (this.minutes !== null && this.minutes.source !== 'live') {
        this.minutesFinalized = true;
      }
      this.finalSummary = (obj['finalSummary'] as string) ?? '';
      this.gapAnalysis = (obj['gapAnalysis'] as string[]) ?? [];
      this.remindersScheduled = (obj['remindersScheduled'] as number) ?? 0;
      this.mediaImages = (obj['mediaImages'] as MeetingImage[]) ?? [];
      this.manualPoints = (obj['manualPoints'] as string[]) ?? [];
      // 说话人身份绑定属于当前会话，恢复历史会议时重置避免跨会议污染
      this.speakerIdentities = new Map();
      // 导出记录随快照持久化（历史会议可继续打开旧导出）；旧快照无该字段时为空。
      // 旧记录路径/文件是否有效由打开时校验处理，失效的旧 PDF 会从源数据重新生成。
      const snapExports: string[] = (obj['exportFiles'] as string[]) ?? [];
      const validExports: string[] = [];
      for (const f of snapExports) {
        if (typeof f === 'string' && f.length > 0) {
          validExports.push(f);
        }
      }
      this.exportFiles = validExports;
      this.storyboard = null;
      // 兼容旧快照（无 minutes）：由分段摘要重建实时纪要，避免历史页空白
      if (this.minutes === null) {
        // 无纪要时不得被残留的 finalized 标记阻断重建
        this.minutesFinalized = false;
        if (this.summaries.length > 0) {
          this.rebuildLiveMinutes();
        }
      }
    } catch (e) {
      console.error(`[Context] restore error: ${JSON.stringify(e)}`);
    }
  }
}

export const meetingContext: MeetingContext = MeetingContext.getInstance();
