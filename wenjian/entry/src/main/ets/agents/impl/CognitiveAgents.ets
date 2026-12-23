// 认知 Agent 群：Summary（增量摘要）/ Action（决议待办）/ Critic（质控仲裁）/ Delivery（交付）。
import { AgentMessage, ChunkSummary, ActionItemDraft, MeetingMinutes,
  TopicSection, DecisionItem, MeetingState, UtteranceBlock } from '../../data/Models';
import { AgentBase } from '../AgentBase';
import { meetingContext } from '../MeetingContext';
import { eventBus, Topics } from '../../common/EventBus';
import { qcEngine } from '../../qc/QcEngine';
import { DeepSeekAdapter, ChatMessage } from '../../adapters/DeepSeekAdapter';
import { aigcLabeler } from '../../security/AigcLabeler';
import { evidenceGuard, Certainty, EvidenceChunk, EvidenceVerdict } from '../../data/EvidenceGuard';
import { LocalModelClient } from '../../ai/LocalModelClient';
import { LocalSummary } from '../../ai/LocalSummary';
import { TextDedup } from '../../common/TextDedup';
import { reminderService } from '../../common/ReminderService';
import { meetingRepo } from '../../data/MeetingRepository';

function extractJson(raw: string): string {
  const a: number = raw.indexOf('{');
  const b: number = raw.lastIndexOf('}');
  return a >= 0 && b > a ? raw.substring(a, b + 1) : raw;
}

function errText(e: Object): string {
  if (e instanceof Error) {
    return e.message.length > 0 ? e.message : e.name;
  }
  if (typeof e === 'string') {
    return e as string;
  }
  try {
    return JSON.stringify(e);
  } catch (err) {
    return 'unknown error';
  }
}

interface LocalChunkResult {
  topic: string;
  keyPoints: string[];
  decisions: string[];
}

interface LlmChunkResult {
  topic: string;
  keyPoints: string[];
  decisions: string[];
  actionItems: LlmAction[];
}
interface LlmAction {
  description: string;
  ownerName: string;
  dueText: string;
}
interface LlmMinutes {
  overview: string;
  topics: LlmTopic[];
  decisions: LlmDecision[];
  actionItems: LlmAction[];
}
interface LlmTopic { title: string; keyPoints: string[]; }
interface LlmDecision { text: string; sourceUtteranceIds: string[]; }

const MAP_PROMPT: string =
  '你是会议纪要助手。从逐字稿片段提取：topic(议题)、keyPoints(要点数组)、decisions(决议数组)、actionItems(待办数组，每项含description/ownerName/dueText)。' +
  '严格约束：只用原文信息；禁止编造人名日期数字；ownerName 必须是原文出现过的人；无法确定填 null；ownerName 不能默认等于发言者本人。输出 JSON。';

const REDUCE_PROMPT: string =
  '你是会议纪要助手。基于完整会议原文（语音转写，可能含口语停顿时），重新组织出专业纪要：' +
  'overview(3-5条概要)、topics(议题数组，每项title/keyPoints)、decisions(决议数组，每项text/sourceUtteranceIds)、actionItems(待办数组，每项description/ownerName/dueText)。' +
  '议题要求：3-8 个实质性讨论主题，标题必须概括完整含义（6-18字）；' +
  '绝不能把"下一步""我安排""生成"这类句子碎片当作议题；把同义或连续的内容合并为一个议题；' +
  '严格约束：只用原文信息；禁止编造人名日期数字；无法确定填 null。输出 JSON。';

/** 查找 utterance 文本（也兼容 chunkId 直接对应 utteranceId） */
function sourceTextOf(id: string): string {
  const u = meetingContext.utterances.find((x: UtteranceBlock) => x.utteranceId === id);
  if (u !== undefined) {
    return u.displayText.length > 0 ? u.displayText : u.machineText;
  }
  const s = meetingContext.summaries.find((x: ChunkSummary) => x.chunkId === id);
  if (s !== undefined) {
    return `${s.topic} ${s.keyPoints.join('；')}`.trim();
  }
  return '';
}

function sourceExists(id: string): boolean {
  if (meetingContext.utterances.some((x: UtteranceBlock) => x.utteranceId === id)) {
    return true;
  }
  return meetingContext.summaries.some((x: ChunkSummary) => x.chunkId === id);
}

/** 按文本相似把摘要/决议映射到已有 utterance 来源 */
function findSourcesByText(text: string): string[] {
  const key: string = TextDedup.norm(text);
  if (key.length < 4) {
    return [];
  }
  const probe: string = key.substring(0, Math.min(8, key.length));
  const shortProbe: string = key.substring(0, Math.min(4, key.length));
  const out: string[] = [];
  for (const u of meetingContext.utterances) {
    const src: string = u.displayText.length > 0 ? u.displayText : u.machineText;
    const t: string = TextDedup.norm(src);
    if (t.indexOf(probe) >= 0 || (shortProbe.length >= 4 && t.indexOf(shortProbe) >= 0)) {
      out.push(u.utteranceId);
      if (out.length >= 2) {
        break;
      }
    }
  }
  return out;
}

/** 声明与来源文本的字符覆盖率 → 相似度（喂给 EvidenceGuard.gate） */
function claimSimilarity(claim: string, source: string): number {
  const c: string = TextDedup.norm(claim);
  const s: string = TextDedup.norm(source);
  if (c.length === 0 || s.length === 0) {
    return 0;
  }
  if (s.indexOf(c) >= 0 || c.indexOf(s) >= 0) {
    return 1;
  }
  let hit: number = 0;
  for (let i: number = 0; i < c.length; i++) {
    if (s.indexOf(c.charAt(i)) >= 0) {
      hit++;
    }
  }
  const coverage: number = hit / c.length;
  return 0.5 + 0.5 * coverage;
}

/** 增量摘要 Agent：先把碎转写聚合成"发言块"，再对整块做智能摘要 */
export class SummaryAgent extends AgentBase {
  readonly id: string = 'summary';
  readonly name: string = '增量摘要Agent';

  private static readonly MAX_CHARS: number = 260;
  private static readonly MAX_MS: number = 20000;
  private static readonly MIN_SPLIT_CHARS: number = 60;

  private bufText: string = '';
  private bufFirstId: string = '';
  private bufSpeaker: number = -1;
  private bufStartMs: number = 0;
  private bufTimer: number = -1;
  private bufIds: Set<string> = new Set<string>();
  /** 已进入最终纪要生成的会议 ID：迟到的分段摘要不再覆盖最终纪要 */
  private finalizedMeetingId: string = '';

  async handle(msg: AgentMessage): Promise<void> {
    if (msg.type === Topics.ASR_FINAL || msg.type === Topics.CHUNK_READY) {
      await this.onChunk(msg);
    } else if (msg.type === 'summary.refresh') {
      await this.refresh(msg);
    } else if (msg.type === Topics.MINUTES_FINALIZE) {
      if (this.bufTimer >= 0) {
        clearTimeout(this.bufTimer);
        this.bufTimer = -1;
      }
      this.finalizedMeetingId = meetingContext.meeting?.id ?? '';
      this.flushBuffer();
      await this.finalize();
    }
  }

  /** 处理新/修订的分段文本 */
  private async onChunk(msg: AgentMessage): Promise<void> {
    const text: string = ((msg.payload['text'] as string) ?? '').trim();
    if (text.length === 0) {
      return;
    }
    // 当前会议已生成最终纪要：迟到的分段（如停止后校对结果）不再触发聚合/重摘，避免污染最终纪要
    if (this.finalizedMeetingId.length > 0 &&
      this.finalizedMeetingId === (meetingContext.meeting?.id ?? '')) {
      return;
    }
    const speaker: number = (msg.payload['speakerIndex'] as number) ?? 0;
    const chunkId: string = (msg.payload['chunkId'] as string) ?? `agg_${Date.now()}`;
    const startMs: number = (msg.payload['startTimeMs'] as number) ?? Date.now();
    const revision: number = (msg.payload['revision'] as number) ?? 1;

    // 已摘要过的 chunk 修订（如实时校对修正后重发）：按新 revision 重摘，不重复拼接
    const existing = meetingContext.summaries.find((s: ChunkSummary) => s.chunkId === chunkId);
    if (existing !== undefined) {
      if (revision > existing.textRevision) {
        await this.summarizeBlock(chunkId, text, revision);
      }
      return;
    }
    // 同一 chunk 仍在聚合缓冲中：先冲刷已有缓冲再按新文本重摘，避免重复
    if (this.bufIds.has(chunkId)) {
      this.flushBuffer();
      await this.summarizeBlock(chunkId, text, revision);
      return;
    }
    this.accumulate(text, speaker, chunkId, startMs);
  }

  /** 按 chunkIds 重摘（文本修订后刷新摘要并更新 revision） */
  private async refresh(msg: AgentMessage): Promise<void> {
    const raw: Object = msg.payload['chunkIds'];
    const ids: string[] = [];
    if (Array.isArray(raw)) {
      for (const item of (raw as Object[])) {
        if (typeof item === 'string' && (item as string).length > 0) {
          ids.push(item as string);
        }
      }
    } else if (typeof raw === 'string' && (raw as string).length > 0) {
      ids.push(raw as string);
    }
    for (const id of ids) {
      const u = meetingContext.utterances.find((x: UtteranceBlock) => x.utteranceId === id);
      if (u === undefined) {
        continue;
      }
      const text: string = u.displayText.length > 0 ? u.displayText : u.machineText;
      if (text.length === 0) {
        continue;
      }
      const revision: number = u.revision;
      const existing = meetingContext.summaries.find((s: ChunkSummary) => s.chunkId === id);
      if (existing !== undefined && existing.textRevision >= revision) {
        continue;
      }
      await this.summarizeBlock(id, text, revision);
    }
  }

  /** 把连续碎句聚合为完整发言块；说话人切换且已有足够内容、超长或超时才切块 */
  private accumulate(text: string, speaker: number, chunkId: string, startMs: number): void {
    if (this.bufText.length === 0) {
      this.bufFirstId = chunkId;
      this.bufSpeaker = speaker;
      this.bufStartMs = startMs;
      this.bufText = text;
      this.bufIds.add(chunkId);
    } else {
      const speakerChanged: boolean = speaker !== this.bufSpeaker;
      const overLen: boolean = this.bufText.length + text.length > SummaryAgent.MAX_CHARS;
      const overTime: boolean = startMs - this.bufStartMs > SummaryAgent.MAX_MS;
      const enough: boolean = this.bufText.length >= SummaryAgent.MIN_SPLIT_CHARS;
      if ((speakerChanged && enough) || overLen || overTime) {
        this.flushBuffer();
        this.bufFirstId = chunkId;
        this.bufSpeaker = speaker;
        this.bufStartMs = startMs;
        this.bufText = text;
        this.bufIds.add(chunkId);
      } else {
        this.bufText = SummaryAgent.join(this.bufText, text);
        this.bufIds.add(chunkId);
        if (speakerChanged) {
          this.bufSpeaker = speaker;
        }
      }
    }
    if (this.bufTimer < 0) {
      this.bufTimer = setTimeout((): void => {
        this.bufTimer = -1;
        this.flushBuffer();
      }, SummaryAgent.MAX_MS);
    }
  }

  /** 标点感知拼接，避免碎词直接粘连 */
  private static join(a: string, b: string): string {
    if (a.length === 0) {
      return b;
    }
    const last: string = a.charAt(a.length - 1);
    if ('。！？!?；;，,、'.indexOf(last) >= 0) {
      return a + b;
    }
    return `${a}，${b}`;
  }

  private flushBuffer(): void {
    if (this.bufText.length === 0) {
      return;
    }
    const text: string = this.bufText;
    const chunkId: string = this.bufFirstId.length > 0 ? this.bufFirstId : `agg_${Date.now()}`;
    this.bufText = '';
    this.bufFirstId = '';
    this.bufSpeaker = -1;
    this.bufStartMs = 0;
    this.bufIds = new Set<string>();
    this.summarizeBlock(chunkId, text, 1).catch((e: Object): void => {
      console.error(`[Summary] summarize buffer failed: ${errText(e)}`);
    });
  }

  private async summarizeBlock(chunkId: string, text: string, revision: number): Promise<void> {
    if (text.length < 4) {
      return;
    }
    // 1) 端侧规则摘要立即上屏：保证实时纪要任何网络条件下都有内容
    const local = await LocalSummary.chunk(text);
    this.applyChunk(chunkId, revision, {
      topic: local.topic,
      keyPoints: local.keyPoints,
      decisions: local.decisions,
      actionItems: []
    }, false);
    // 2) 云端（犀照同步的 DeepSeek）异步增强整块内容
    const llm = DeepSeekAdapter.getInstance();
    if (llm.available() && text.length >= 16) {
      this.enhanceChunk(chunkId, revision, text);
    }
  }

  private applyChunk(chunkId: string, revision: number, result: LlmChunkResult, pushActions: boolean): void {
    const current = meetingContext.summaries.find((s: ChunkSummary) => s.chunkId === chunkId);
    if (current !== undefined && current.textRevision > revision) {
      return;
    }
    const actions: ActionItemDraft[] = (result.actionItems ?? []).map((a: LlmAction): ActionItemDraft => ({
      description: a.description ?? '',
      ownerName: (a.ownerName ?? '').trim(),
      dueText: a.dueText ?? '',
      confidence: a.ownerName ? 0.85 : 0.5,
      sourceUtteranceIds: [chunkId]
    }));
    const summary: ChunkSummary = {
      chunkId: chunkId,
      textRevision: revision,
      topic: result.topic ?? '讨论',
      keyPoints: result.keyPoints ?? [],
      decisions: result.decisions ?? [],
      actionItems: actions
    };
    meetingContext.addSummary(summary);
    // 最终纪要已生成后，迟到的分段摘要只更新摘要列表，不再重建/覆盖最终纪要
    if (this.finalizedMeetingId.length > 0 &&
      this.finalizedMeetingId === (meetingContext.meeting?.id ?? '')) {
      return;
    }
    if (meetingContext.isMinutesFinalized()) {
      return;
    }
    if (pushActions) {
      for (const a of actions) {
        // 待办去重：同描述+同负责人不重复追加
        const dup: boolean = meetingContext.actionItems.some((it: ActionItemDraft): boolean =>
          TextDedup.norm(it.description) === TextDedup.norm(a.description) &&
          TextDedup.norm(it.ownerName) === TextDedup.norm(a.ownerName));
        if (!dup) {
          meetingContext.actionItems.push(a);
        } else {
          // 已有同项：补充来源 utterance，避免溯源缺失
          const hit = meetingContext.actionItems.find((it: ActionItemDraft): boolean =>
            TextDedup.norm(it.description) === TextDedup.norm(a.description) &&
            TextDedup.norm(it.ownerName) === TextDedup.norm(a.ownerName));
          if (hit !== undefined && hit.sourceUtteranceIds.indexOf(chunkId) < 0) {
            hit.sourceUtteranceIds.push(chunkId);
          }
        }
      }
    }
    meetingContext.rebuildLiveMinutes();
    eventBus.emit(Topics.SUMMARY_READY, { chunkId: chunkId });
  }

  /** 云端增强：失败静默保留本地摘要，不中断实时纪要 */
  private async enhanceChunk(chunkId: string, revision: number, text: string): Promise<void> {
    const llm = DeepSeekAdapter.getInstance();
    const msgs: ChatMessage[] = [
      { role: 'system', content: MAP_PROMPT },
      { role: 'user', content: text }
    ];
    try {
      const enhanced = await llm.chatJson<LlmChunkResult>(msgs,
        '{topic:string,keyPoints:string[],decisions:string[],actionItems:{description:string,ownerName:string|null,dueText:string|null}[]}');
      if (enhanced === null) {
        return;
      }
      const current = meetingContext.summaries.find((s: ChunkSummary) => s.chunkId === chunkId);
      if (current !== undefined && current.textRevision > revision) {
        return;
      }
      this.applyChunk(chunkId, revision, enhanced, true);
    } catch (e) {
      console.error(`[Summary] cloud enhance failed: ${errText(e as Object)}`);
    }
  }

  /** 将超长原文压缩到字符预算内：保留开头与结尾，中间等距采样，避免丢失早期议题 */
  private static fitEvidence(full: string, budget: number): string {
    if (full.length <= budget) {
      return full;
    }
    const keep: number = Math.floor(budget * 0.4);
    const head: string = full.substring(0, keep);
    const tail: string = full.substring(full.length - keep);
    const midBudget: number = budget - head.length - tail.length - 24;
    let mid: string = '';
    if (midBudget > 0) {
      const start: number = Math.floor((full.length - midBudget) / 2);
      mid = full.substring(start, start + midBudget);
    }
    return `${head}\n……（中段内容已采样，详见分段要点）……\n${mid}\n……（以上为中段采样）……\n${tail}`;
  }

  /** 最终待办来源：优先从已有 chunk/待办映射继承 sourceUtteranceIds */
  private resolveActionSources(a: LlmAction): string[] {
    const descKey: string = TextDedup.norm(a.description ?? '');
    const ownerKey: string = TextDedup.norm(a.ownerName ?? '');
    const matched: string[] = [];
    for (const it of meetingContext.actionItems) {
      const k: string = TextDedup.norm(it.description);
      if (k.length > 0 && (k === descKey || k.indexOf(descKey) >= 0 || descKey.indexOf(k) >= 0)) {
        if (ownerKey.length === 0 || TextDedup.norm(it.ownerName) === ownerKey || it.ownerName.length === 0) {
          for (const sid of it.sourceUtteranceIds) {
            if (matched.indexOf(sid) < 0) {
              matched.push(sid);
            }
          }
        }
      }
    }
    if (matched.length === 0) {
      for (const s of meetingContext.summaries) {
        for (const it of s.actionItems) {
          const k: string = TextDedup.norm(it.description);
          if (k.length > 0 && (k === descKey || k.indexOf(descKey) >= 0 || descKey.indexOf(k) >= 0)) {
            const sid: string = it.sourceUtteranceIds.length > 0 ? it.sourceUtteranceIds[0] : s.chunkId;
            if (matched.indexOf(sid) < 0) {
              matched.push(sid);
            }
          }
        }
      }
    }
    if (matched.length === 0) {
      return findSourcesByText(a.description ?? '');
    }
    return matched;
  }

  private resolveDecisionSources(d: LlmDecision): string[] {
    const out: string[] = [];
    for (const sid of (d.sourceUtteranceIds ?? [])) {
      if (typeof sid === 'string' && sid.length > 0 && sourceExists(sid as string)) {
        out.push(sid as string);
      }
    }
    if (out.length > 0) {
      return out;
    }
    return findSourcesByText(d.text ?? '');
  }

  private topicSources(t: LlmTopic, summaries: ChunkSummary[]): string[] {
    const titleKey: string = TextDedup.norm(t.title ?? '');
    const out: string[] = [];
    for (const s of summaries) {
      if (titleKey.length >= 2 && TextDedup.norm(s.topic).indexOf(titleKey) >= 0) {
        if (out.indexOf(s.chunkId) < 0) {
          out.push(s.chunkId);
        }
        continue;
      }
      for (const p of (t.keyPoints ?? [])) {
        const pk: string = TextDedup.norm(p);
        if (pk.length >= 4) {
          for (const sp of s.keyPoints) {
            if (TextDedup.norm(sp).indexOf(pk) >= 0 || pk.indexOf(TextDedup.norm(sp)) >= 0) {
              if (out.indexOf(s.chunkId) < 0) {
                out.push(s.chunkId);
              }
              break;
            }
          }
        }
      }
    }
    if (out.length === 0) {
      for (const s of summaries) {
        out.push(s.chunkId);
      }
    }
    return out;
  }

  private async finalize(): Promise<void> {
    const llm = DeepSeekAdapter.getInstance();
    const meeting = meetingContext.meeting;
    if (meeting === null) {
      return;
    }
    // 构建证据包：使用整场会议原文（不再只取最后 80 句），并按字符预算做头/中/尾采样，
    // 保证长时间会议的开头议题（开场、背景、早期决议）也进入最终纪要。
    const summaries = meetingContext.summaries;
    const finals = meetingContext.utterances.filter((u): boolean => u.isFinal);
    const fullText: string = finals.map((u): string =>
      u.displayText.length > 0 ? u.displayText : u.machineText).join('。');
    const evidence: string = SummaryAgent.fitEvidence(fullText, 18000);
    const summariesText = summaries.map((s: ChunkSummary) =>
      `议题:${s.topic}; 要点:${s.keyPoints.join('|')}`).join('\n');
    const templateHint: string = meetingContext.meetingTemplate.length > 0
      ? meetingContext.meetingTemplate : 'general';
    // 空会议保护：没有任何发言/摘要时不得调用大模型凭空生成纪要，直接给出如实结果
    if (finals.length === 0 && summaries.length === 0) {
      const emptyMinutes: MeetingMinutes = {
        meetingId: meeting.id,
        overview: '本次会议未记录到发言内容，未生成议题、决议与待办。',
        topics: [], decisions: [], actionItems: [],
        generatedAt: Date.now(), source: 'on-device', version: 1
      };
      meetingContext.setFinalMinutes(emptyMinutes);
      meetingContext.setState(MeetingState.DELIVERED);
      eventBus.emit(Topics.MINUTES_READY, { meetingId: meeting.id });
      return;
    }
    let finalData: LlmMinutes | null = null;
    let provider: string = 'on-device';
    if (llm.available()) {
      try {
        const msgs: ChatMessage[] = [
          { role: 'system', content: `${REDUCE_PROMPT}\n会议模板：${templateHint}` },
          { role: 'user', content: `会议原文:\n${evidence}\n\n已有要点提示（仅参考，需重新组织）：\n${summariesText}` }
        ];
        const data: LlmMinutes | null = await llm.chatJson<LlmMinutes>(msgs,
          '{overview:string,topics:{title:string,keyPoints:string[]}[],decisions:{text:string,sourceUtteranceIds:string[]}[],actionItems:{description:string,ownerName:string,dueText:string}[]}');
        if (data !== null) {
          finalData = data;
          provider = 'deepseek';
        }
      } catch (e) {
        console.error(`[Summary] cloud finalize failed: ${errText(e as Object)}`);
      }
    }
    if (finalData === null && await LocalModelClient.available()) {
      try {
        const msgs: ChatMessage[] = [
          { role: 'system', content: `${REDUCE_PROMPT}\n会议模板：${templateHint}` },
          { role: 'user', content: `会议原文:\n${evidence}\n\n已有要点提示（仅参考，需重新组织）：\n${summariesText}` }
        ];
        const raw: string = await LocalModelClient.chat(msgs, 0.2);
        const p: LlmMinutes = JSON.parse(extractJson(raw)) as LlmMinutes;
        if (p.overview !== undefined) {
          finalData = p;
          provider = 'local-model';
        }
      } catch (e) {
        console.error(`[Summary] local finalize failed: ${errText(e as Object)}`);
      }
    }
    if (finalData === null) {
      finalData = this.fallbackMinutes(summaries);
      provider = 'on-device';
    }
    const topics: TopicSection[] = (finalData.topics ?? []).map((t: LlmTopic): TopicSection => ({
      title: t.title ?? '议题',
      keyPoints: t.keyPoints ?? [],
      sourceChunkIds: this.topicSources(t, summaries)
    }));
    // 决议：来源必须可溯源到 utterance；并过 EvidenceGuard 确定性漂移保护
    const decisions: DecisionItem[] = [];
    const downgraded: string[] = [];
    for (const d of (finalData.decisions ?? [])) {
      const sources: string[] = this.resolveDecisionSources(d);
      let original: string = '';
      for (const sid of sources) {
        const t: string = sourceTextOf(sid);
        if (t.length > 0) {
          original += (original.length > 0 ? '。' : '') + t;
        }
      }
      if (original.length === 0) {
        original = fullText.substring(0, 4000);
      }
      const capped: Certainty = evidenceGuard.capCertainty(original, Certainty.DECIDED);
      if (capped !== Certainty.DECIDED) {
        // 原文语气不确定，不得升级为决议：降级为待确认要点
        downgraded.push(d.text ?? '');
        continue;
      }
      decisions.push({ text: d.text ?? '', sourceUtteranceIds: sources });
    }
    if (downgraded.length > 0) {
      topics.push({
        title: '待确认事项',
        keyPoints: TextDedup.unique(downgraded),
        sourceChunkIds: summaries.map((s: ChunkSummary) => s.chunkId)
      });
    }
    const actions: ActionItemDraft[] = (finalData.actionItems ?? []).map((a: LlmAction): ActionItemDraft => {
      const sources: string[] = this.resolveActionSources(a);
      return {
        description: a.description ?? '',
        ownerName: (a.ownerName ?? '').trim(),
        dueText: a.dueText ?? '',
        confidence: sources.length > 0 ? 0.8 : 0.4,
        sourceUtteranceIds: sources
      };
    });
    // EvidenceGuard：无来源的待办降置信并标记待确认
    for (const a of actions) {
      if (a.sourceUtteranceIds.length === 0) {
        a.confidence = Math.min(a.confidence, 0.3);
        if (a.ownerName.length === 0) {
          a.ownerName = '待确认';
        }
      }
    }
    const minutes: MeetingMinutes = {
      meetingId: meeting.id,
      overview: finalData.overview ?? '',
      topics: topics,
      decisions: decisions,
      actionItems: actions,
      generatedAt: Date.now(),
      source: provider,
      version: 1
    };
    meetingContext.setFinalMinutes(minutes);
    meetingContext.setState(MeetingState.DELIVERED);
    eventBus.emit(Topics.MINUTES_READY, { meetingId: meeting.id });
  }

  private fallbackMinutes(summaries: ChunkSummary[]): LlmMinutes {
    const topics: LlmTopic[] = summaries.map((s): LlmTopic => ({ title: s.topic, keyPoints: s.keyPoints }));
    const actions: LlmAction[] = meetingContext.actionItems.map((a: ActionItemDraft): LlmAction => ({
      description: a.description, ownerName: a.ownerName, dueText: a.dueText
    }));
    return { overview: `本次会议共讨论 ${summaries.length} 个议题。`, topics: topics, decisions: [], actionItems: actions };
  }
}

/** 决议待办 Agent（对摘要结果做责任人/时间二次核验，防"假结构"） */
export class ActionAgent extends AgentBase {
  readonly id: string = 'action';
  readonly name: string = '决议待办Agent';

  async handle(msg: AgentMessage): Promise<void> {
    if (msg.type !== Topics.SUMMARY_READY) {
      return;
    }
    this.verifyActions();
    eventBus.emit(Topics.ACTION_READY, { count: meetingContext.actionItems.length });
  }

  /** 真实核验：ownerName 是发言者本人且原文无明确指派时降置信并标待确认 */
  private verifyActions(): void {
    const assignmentRe: RegExp = /(由|让|请|安排|交给|指派|负责|牵头|跟进|对接|处理)/;
    for (const item of meetingContext.actionItems) {
      item.ownerName = (item.ownerName ?? '').trim();
      let sourceText: string = '';
      let speakerLabel: string = '';
      let speakerAlt: string = '';
      for (const sid of item.sourceUtteranceIds) {
        const u = meetingContext.utterances.find((x: UtteranceBlock) => x.utteranceId === sid);
        if (u !== undefined) {
          const t: string = u.displayText.length > 0 ? u.displayText : u.machineText;
          sourceText += (sourceText.length > 0 ? '。' : '') + t;
          if (speakerLabel.length === 0) {
            speakerLabel = meetingContext.speakerName(u.speakerIndex);
            speakerAlt = `说话人 ${u.speakerIndex}`;
          }
        } else {
          const t: string = sourceTextOf(sid);
          if (t.length > 0) {
            sourceText += (sourceText.length > 0 ? '。' : '') + t;
          }
        }
      }
      if (item.ownerName.length === 0) {
        item.ownerName = '待确认';
        item.confidence = Math.min(item.confidence, 0.4);
        continue;
      }
      const isSpeakerSelf: boolean = speakerLabel.length > 0 &&
        (item.ownerName === speakerLabel || item.ownerName === speakerAlt);
      if (isSpeakerSelf && !assignmentRe.test(sourceText)) {
        // 无明确指派却把发言人自己当负责人：降置信并标待确认
        item.ownerName = '待确认';
        item.confidence = Math.min(item.confidence, 0.4);
        continue;
      }
      if (sourceText.length === 0) {
        // 没有来源 utterance 的待办不可信
        item.confidence = Math.min(item.confidence, 0.35);
        continue;
      }
      if (item.ownerName !== '待确认' && sourceText.indexOf(item.ownerName) < 0) {
        // 原文未出现该负责人姓名：降低置信度，交人工确认
        item.confidence = Math.min(item.confidence, 0.6);
      }
      if (isSpeakerSelf) {
        // 发言人自领任务且原文有指派/承诺语境：保留但适度降低默认置信
        item.confidence = Math.min(item.confidence, 0.75);
      }
    }
  }
}

/** 质控 Agent（置信度加权 + 溯源校验 + 冲突消解） */
export class CriticAgent extends AgentBase {
  readonly id: string = 'critic';
  readonly name: string = '质控仲裁Agent';

  /** 确定性漂移保护（第 39 轮）：不确定原文不得升级为决议级摘要 */
  guardCertainty(original: string, summaryCertainty: Certainty): Certainty {
    return evidenceGuard.capCertainty(original, summaryCertainty);
  }

  /** 置信度熔断（第 32 轮）：证据不足则弃权 */
  guardEvidence(chunks: EvidenceChunk[]): EvidenceVerdict {
    return evidenceGuard.gate(chunks);
  }

  async handle(msg: AgentMessage): Promise<void> {
    if (msg.type === Topics.MINUTES_READY) {
      this.auditMinutes();
      return;
    }
    this.auditActions();
  }

  /** 用 EvidenceGuard 校验单条待办是否有可溯源 utterance 且与原文一致 */
  private checkActionEvidence(item: ActionItemDraft): boolean {
    const chunks: EvidenceChunk[] = [];
    for (const sid of item.sourceUtteranceIds) {
      const t: string = sourceTextOf(sid);
      if (t.length === 0) {
        continue;
      }
      const sim: number = claimSimilarity(item.description, t);
      chunks.push({
        chunkId: sid,
        text: t,
        similarity: sim,
        sourceUtteranceIds: [sid]
      });
    }
    if (chunks.length === 0) {
      return false;
    }
    const verdict: EvidenceVerdict = this.guardEvidence(chunks);
    if (!verdict.pass) {
      item.confidence = Math.min(item.confidence, 0.4);
      return false;
    }
    return true;
  }

  private auditActions(): void {
    let suspicious: number = 0;
    for (const item of meetingContext.actionItems) {
      if (item.sourceUtteranceIds.length === 0) {
        item.confidence = Math.min(item.confidence, 0.3);
        suspicious++;
        continue;
      }
      if (!this.checkActionEvidence(item)) {
        suspicious++;
      }
    }
    if (suspicious > 0) {
      eventBus.emit(Topics.QA_ALERT, { agentId: 'action', issue: 'unsourced_actions', count: suspicious });
    } else {
      eventBus.emit(Topics.QA_PASS, {});
    }
  }

  /** 最终纪实质控：决议确定性保护 + 议题/待办溯源核验 */
  private auditMinutes(): void {
    const m = meetingContext.minutes;
    if (m === null) {
      eventBus.emit(Topics.QA_PASS, {});
      return;
    }
    let suspicious: number = 0;
    let downgraded: number = 0;
    // 决议：来源缺失或原文语气不确定 → 降级为议题待确认要点
    const kept: DecisionItem[] = [];
    const demoted: string[] = [];
    for (const d of m.decisions) {
      let original: string = '';
      for (const sid of d.sourceUtteranceIds) {
        const t: string = sourceTextOf(sid);
        if (t.length > 0) {
          original += (original.length > 0 ? '。' : '') + t;
        }
      }
      if (d.sourceUtteranceIds.length === 0 || original.length === 0) {
        suspicious++;
        demoted.push(d.text);
        continue;
      }
      const capped: Certainty = this.guardCertainty(original, Certainty.DECIDED);
      if (capped !== Certainty.DECIDED) {
        demoted.push(d.text);
        downgraded++;
        continue;
      }
      kept.push(d);
    }
    if (demoted.length > 0) {
      m.decisions = kept;
      let target: TopicSection | undefined = m.topics.find((t: TopicSection) => t.title === '待确认事项');
      if (target === undefined) {
        target = { title: '待确认事项', keyPoints: [], sourceChunkIds: [] };
        m.topics.push(target);
      }
      for (const text of demoted) {
        if (target.keyPoints.indexOf(text) < 0) {
          target.keyPoints.push(text);
        }
      }
    }
    for (const t of m.topics) {
      if (t.sourceChunkIds.length === 0 && t.title !== '待确认事项') {
        suspicious++;
      }
    }
    for (const a of m.actionItems) {
      if (a.sourceUtteranceIds.length === 0) {
        a.confidence = Math.min(a.confidence, 0.3);
        suspicious++;
        continue;
      }
      if (!this.checkActionEvidence(a)) {
        suspicious++;
      }
    }
    if (suspicious > 0 || downgraded > 0) {
      eventBus.emit(Topics.QA_ALERT, {
        agentId: 'critic', issue: 'evidence_guard', count: suspicious, downgraded: downgraded
      });
    } else {
      eventBus.emit(Topics.QA_PASS, {});
    }
  }
}

/** 交付 Agent（Markdown 渲染 + 溯源信息） */
export class DeliveryAgent extends AgentBase {
  readonly id: string = 'delivery';
  readonly name: string = '交付Agent';

  async handle(msg: AgentMessage): Promise<void> {
    if (msg.type !== Topics.MINUTES_FINALIZE && msg.type !== 'minutes.export') {
      return;
    }
    const m = meetingContext.minutes;
    if (m === null) {
      return;
    }
    const md = this.renderMarkdown(m);
    // 2026 合规 P0：AI 生成内容加显式标识（《标识办法》2025-09-01）
    const labeled = aigcLabeler.explicitText(md, true);
    eventBus.emit('minutes.markdown', { markdown: labeled, meetingId: m.meetingId });
  }

  renderMarkdown(m: MeetingMinutes): string {
    const lines: string[] = [];
    lines.push('# 会议纪要');
    lines.push('');
    lines.push('## 概要');
    lines.push(m.overview);
    lines.push('');
    lines.push('## 议题讨论');
    for (const t of m.topics) {
      lines.push(`### ${t.title}`);
      for (const p of t.keyPoints) {
        lines.push(`- ${p}`);
      }
    }
    lines.push('');
    lines.push('## 决议事项');
    for (let i: number = 0; i < m.decisions.length; i++) {
      lines.push(`${i + 1}. ${m.decisions[i].text}`);
    }
    lines.push('');
    lines.push('## 待办事项');
    for (const item of m.actionItems) {
      const owner = item.ownerName.length > 0 ? item.ownerName : '待确认';
      const due = item.dueText.length > 0 ? item.dueText : '时间待定';
      lines.push(`- [ ] ${owner}：${item.description}（${due}）`);
    }
    lines.push('');
    lines.push(qcEngine.formatMarkdownSection());
    lines.push('');
    lines.push(`> 生成时间：${new Date(m.generatedAt).toISOString()} ｜ 来源：${m.source} ｜ 机器起草，人工确认`);
    return lines.join('\n');
  }
}

/** 会议总结 Agent：汇总纪要、思维图、交互、资料与画面，生成结构化总结。 */
export class DigestAgent extends AgentBase {
  readonly id: string = 'digest';
  readonly name: string = '会议总结Agent';

  async handle(msg: AgentMessage): Promise<void> {
    if (msg.type !== Topics.MINUTES_READY) {
      return;
    }
    const m = meetingContext.minutes;
    if (m === null) {
      return;
    }
    const parts: string[] = [];
    parts.push(`概要：${m.overview}`);
    for (const t of m.topics) {
      parts.push(`议题「${t.title}」：${t.keyPoints.join('；')}`);
    }
    for (const d of m.decisions) {
      parts.push(`决议：${d.text}`);
    }
    for (const a of m.actionItems) {
      parts.push(`待办：${a.description}（${a.ownerName.length > 0 ? a.ownerName : '待确认'}，${a.dueText.length > 0 ? a.dueText : '时间待定'}）`);
    }
    const labels: string[] = [];
    for (const n of meetingContext.graphNodes.slice(0, 24)) {
      labels.push(n.label);
    }
    if (labels.length > 0) {
      parts.push(`思维图：${labels.join('、')}`);
    }
    const inter: string[] = [];
    for (const i of meetingContext.interactions.slice(-12)) {
      inter.push(i.rawText);
    }
    if (inter.length > 0) {
      parts.push(`用户交互：${inter.join('；')}`);
    }
    const mats: string[] = [];
    for (const k of meetingContext.knowledge.slice(-10)) {
      mats.push(`${k.type}/${k.source}：${k.content.substring(0, 180)}`);
    }
    if (mats.length > 0) {
      parts.push(`资料与画面：${mats.join(' | ')}`);
    }
    const ctx: string = parts.join('\n').substring(0, 12000);
    const prompt = '你是会议总结助手。基于给定材料写一份中文会议总结，使用 Markdown，必须包含：' +
      '## 一句话结论、## 关键结论、## 决议、## 待办（表格：事项/负责人/时间）、## 风险与分歧、## 资料与画面要点、## 后续建议。' +
      '只使用材料中的信息，缺失写“未提及”，禁止编造。';
    let text: string = '';
    const llm = DeepSeekAdapter.getInstance();
    const msgs: ChatMessage[] = [
      { role: 'system', content: prompt },
      { role: 'user', content: ctx }
    ];
    try {
      if (llm.available()) {
        text = await llm.chat(msgs);
      } else if (await LocalModelClient.available()) {
        text = await LocalModelClient.chat(msgs, 0.3);
      }
    } catch (e) {
      console.error(`[Digest] llm failed: ${errText(e as Object)}`);
    }
    if (text.trim().length === 0) {
      text = `## 一句话结论\n${m.overview}\n\n## 关键结论\n${m.topics.map((t) => `- ${t.title}：${t.keyPoints.join('；')}`).join('\n')}\n\n## 决议\n${m.decisions.map((d) => `- ${d.text}`).join('\n')}\n\n## 待办\n${m.actionItems.map((a) => `- ${a.description}（${a.ownerName.length > 0 ? a.ownerName : '待确认'}）`).join('\n')}`;
    }
    meetingContext.finalSummary = text;
    // 流程缺口体检（确定性规则，不编造）：指出纪要里缺负责人/缺截止/缺决议等断点
    const gaps: string[] = this.analyzeGaps(m);
    meetingContext.gapAnalysis = gaps;
    // 期限事件提醒：把能解析出具体时间的待办登记成系统提醒（到点通知，关应用也能提醒）
    try {
      meetingContext.remindersScheduled = await reminderService.schedule(
        m.actionItems, meetingContext.meeting?.title ?? '会议');
    } catch (e) {
      meetingContext.remindersScheduled = 0;
      console.error(`[Digest] reminder schedule failed: ${errText(e as Object)}`);
    }
    eventBus.emit(Topics.FINAL_SUMMARY_READY, { length: text.length });
    eventBus.emit(Topics.GAP_ANALYSIS_READY, {
      gaps: gaps.length, reminders: meetingContext.remindersScheduled
    });
    // 立即落盘快照（含最终纪要/缺口/提醒），保证历史会议回看能看到完整纪要
    const mid: string = meetingContext.meeting?.id ?? '';
    if (mid.length > 0) {
      await meetingRepo.saveSnapshot(mid, meetingContext.snapshot());
    }
  }

  /** 流程缺口分析：从结构上找出会议闭环的断点 */
  private analyzeGaps(m: MeetingMinutes): string[] {
    const gaps: string[] = [];
    const act: ActionItemDraft[] = m.actionItems;
    if (act.length === 0) {
      gaps.push('未识别到任何待办/行动项，请确认是否遗漏');
    }
    const noOwner: number = act.filter((a: ActionItemDraft): boolean =>
      a.ownerName.length === 0 || a.ownerName === '待确认').length;
    if (noOwner > 0) {
      gaps.push(`${noOwner} 项待办缺少明确负责人`);
    }
    const noDue: number = act.filter((a: ActionItemDraft): boolean => a.dueText.trim().length === 0).length;
    if (noDue > 0) {
      gaps.push(`${noDue} 项待办缺少截止时间`);
    }
    if (m.decisions.length === 0) {
      gaps.push('未形成明确决议，建议补充会议结论');
    }
    const emptyTopics: number = m.topics.filter((t: TopicSection): boolean => t.keyPoints.length === 0).length;
    if (emptyTopics > 0) {
      gaps.push(`${emptyTopics} 个议题缺少要点`);
    }
    if (m.decisions.length > 0 && act.length === 0) {
      gaps.push('有决议但没有对应执行待办，落实存在断点');
    }
    const unparse: number = act.filter((a: ActionItemDraft): boolean =>
      a.dueText.trim().length > 0 && reminderService.parseDue(a.dueText) < 0).length;
    if (unparse > 0) {
      gaps.push(`${unparse} 项待办的截止时间描述无法自动识别，提醒可能未生效`);
    }
    return gaps;
  }
}
