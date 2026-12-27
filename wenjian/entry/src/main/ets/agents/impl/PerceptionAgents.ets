// 感知 Agent 群：Perception（引擎准备/音频帧）/ Transcriber（逐字稿）/ Diarization（说话人分离）/
// VoicePrint（声纹）/ MindMap（动态图谱）。这些是编排器激活的基础角色。
import {
  AgentMessage, UtteranceBlock, RecognitionEvent, VadSegmentEvent,
  GraphDelta, KnowledgeFragment, MeetingState
} from '../../data/Models';
import { AgentBase } from '../AgentBase';
import { agentBus } from '../AgentBus';
import { meetingContext } from '../MeetingContext';
import { eventBus, Topics } from '../../common/EventBus';
import { IdUtil } from '../../common/Throttle';
import { speechAdapter } from '../../speech/SpeechAdapter';
import { voicePrintEngine } from '../../speech/VoicePrintEngine';
import { MindMapEngine } from '../../mindmap/MindMapEngine';
import { TextCorrector } from '../../ai/TextCorrector';

/** 感知 Agent：准备 ASR 引擎，转发音频帧与识别事件 */
export class PerceptionAgent extends AgentBase {
  readonly id: string = 'perception';
  readonly name: string = '感知Agent';

  async handle(msg: AgentMessage): Promise<void> {
    if (msg.type === 'engine.prepare') {
      await this.prepare();
    } else if (msg.type === Topics.AUDIO_FRAME) {
      // 暂停/收尾期间真正拦截音频帧，避免暂停后仍继续识别
      const st: MeetingState | undefined = meetingContext.meeting?.state;
      if (st === MeetingState.PAUSED || st === MeetingState.FINALIZING) {
        return;
      }
      const pcm = msg.payload['pcm'] as ArrayBuffer | undefined;
      if (pcm !== undefined) {
        speechAdapter.writeAudio(pcm);
        // 真实音频电平（归一化 RMS），驱动 UI 波形，替代 Math.random 假波形
        eventBus.emit(Topics.AUDIO_LEVEL, { level: PerceptionAgent.rmsLevel(pcm) });
      }
    }
  }

  /** 确定性同音词修正：不依赖模型，保证专有名词正确 */
  static fixDomainWords(s: string): string {
    let out: string = s;
    const pairs: string[][] = [
      ['七兆智能', '犀照智能'], ['夕照智能', '犀照智能'], ['西兆智能', '犀照智能'],
      ['西照智能', '犀照智能'], ['新到智能', '犀照智能'], ['青岛智能', '犀照智能'],
      ['智照智能', '犀照智能'], ['七兆', '犀照'], ['夕照', '犀照'], ['西兆', '犀照'], ['西照', '犀照'],
      ['智能雨', '智能体'], ['智能里', '智能体'], ['智能语言', '智能体'], ['智能体化', '智能体'],
      ['温简', '闻简'], ['文简', '闻简']
    ];
    for (const p of pairs) {
      out = out.split(p[0]).join(p[1]);
    }
    return out;
  }

  /** 真实 RMS 电平（0..1），用于波形可视化 */
  static rmsLevel(pcm: ArrayBuffer): number {
    const samples: number = Math.floor(pcm.byteLength / 2);
    if (samples <= 0) {
      return 0;
    }
    const view: Int16Array = new Int16Array(pcm, 0, samples);
    let sum: number = 0;
    for (let i = 0; i < view.length; i++) {
      const s: number = view[i] / 32768;
      sum += s * s;
    }
    const rms: number = Math.sqrt(sum / view.length);
    const scaled: number = rms * 4.0;
    return scaled > 1 ? 1 : scaled;
  }

  private static readonly DOMAIN_HOTWORDS: string[] = [
    '犀照', '闻简', '3DGS', '现场扫描', '点云', '勘查', '足迹', '指纹',
    '证据链', '笔录', '嫌疑人', '被害人', '监控', '智能体',
    // 威海本地专有名词，改善胶辽官话口音下的地名/机构识别
    '威海', '环翠', '文登', '荣成', '乳山', '石岛', '经区', '高区', '临港'
  ];

  private async prepare(): Promise<void> {
    // 会议热词 + 领域热词，提高专有名词识别率
    const base: string[] = this.ctx.meeting?.hotWords ?? [];
    const hot: string[] = base.concat(PerceptionAgent.DOMAIN_HOTWORDS).slice(0, 100);
    await speechAdapter.prepare({
      onPartial: (text: string): void => {
        eventBus.emit(Topics.ASR_PARTIAL, { text: text });
      },
      onFinal: (ev: RecognitionEvent): void => {
        // 直接投递给转写 Agent；ASR_FINAL 由 SpeechAdapter 统一 emit 给页面
        const payload: Record<string, Object> = {
          'text': ev.text, 'utteranceId': ev.utteranceId,
          'startTimeMs': ev.startTimeMs, 'endTimeMs': ev.endTimeMs,
          'speakerIndex': ev.speakerIndex ?? -1, 'language': ev.language
        };
        if (ev.confidence !== undefined) {
          payload['confidence'] = ev.confidence;
        }
        if (ev.captureId !== undefined) {
          payload['captureId'] = ev.captureId;
        }
        if (ev.engine !== undefined) {
          payload['engine'] = ev.engine;
        }
        const m = agentBus.createMessage('perception', 'transcriber', 'transcript.incoming', payload);
        agentBus.dispatch(m).catch((e: Object): void => {
          const msg: string = e instanceof Error ? e.message : JSON.stringify(e);
          if (msg.indexOf('AGENT_UNAVAILABLE') < 0) {
            console.error(`[Perception] transcript dispatch: ${msg}`);
          }
        });
      },
      onVad: (ev: VadSegmentEvent): void => {
        eventBus.emit(Topics.VAD_SEGMENT, {
          segmentId: ev.segmentId, startTimeMs: ev.startTimeMs,
          endTimeMs: ev.endTimeMs, possibleSpeakerChange: ev.possibleSpeakerChange
        });
      },
      onError: (code: number, message: string): void => {
        eventBus.emit(Topics.QA_ALERT, { agentId: this.id, error: `${code}: ${message}` });
      },
      onBackend: (backend: string): void => {
        eventBus.emit(Topics.CONTEXT_CHANGED, { asrBackend: backend });
      }
    });
    // P0 修复：真正启动识别引擎（此前只 prepare 不 start，导致逐字稿恒空）
    await speechAdapter.start(hot);
    eventBus.emit(Topics.CONTEXT_CHANGED, {
      asrStarted: true, asrBackend: speechAdapter.currentBackend()
    });
  }
}

/** 转写 Agent：把识别结果固化为 UtteranceBlock（保护用户修订） */
export class TranscriberAgent extends AgentBase {
  readonly id: string = 'transcriber';
  readonly name: string = '转写Agent';

  async handle(msg: AgentMessage): Promise<void> {
    if (msg.type !== 'transcript.incoming' && msg.type !== Topics.ASR_FINAL) {
      return;
    }
    const text: string = (msg.payload['text'] as string) ?? '';
    if (text.length === 0) {
      return;
    }
    const utteranceId: string = (msg.payload['utteranceId'] as string) ?? IdUtil.next('utt');
    const speakerIndex: number = (msg.payload['speakerIndex'] as number) ?? 0;
    // 清理流式识别在中文词间插入的空格（"开始 讨论" → "开始讨论"）
    let display: string = text;
    for (let i: number = 0; i < 3; i++) {
      const next: string = display.replace(/([一-龥])\s+([一-龥])/g, '$1$2');
      if (next === display) {
        break;
      }
      display = next;
    }
    display = PerceptionAgent.fixDomainWords(display);
    const meetId: string = meetingContext.meeting?.id ?? '';
    const block: UtteranceBlock = {
      utteranceId: utteranceId,
      speakerIndex: speakerIndex >= 0 ? speakerIndex : 0,
      revision: 1,
      machineText: text,
      displayText: display,
      userEdited: false,
      isFinal: true,
      startTimeMs: (msg.payload['startTimeMs'] as number) ?? Date.now(),
      endTimeMs: (msg.payload['endTimeMs'] as number) ?? Date.now(),
      language: (msg.payload['language'] as string) ?? 'zh-CN'
    };
    // 句子元数据（离线合并回传用）：capture_id / engine / confidence（可为空）
    const capId: string = (msg.payload['captureId'] as string) ?? '';
    const engName: string = (msg.payload['engine'] as string) ?? '';
    const confVal: number | undefined = msg.payload['confidence'] as number | undefined;
    if (capId.length > 0) {
      block.captureId = capId;
    }
    if (engName.length > 0) {
      block.engine = engName;
    }
    if (confVal !== undefined) {
      block.confidence = confVal;
    }
    meetingContext.addUtterance(block);
    // 并行扇出：摘要与思维图同时推进（不串行 await，避免互相拖慢响应）
    // 统一用 displayText（已含同音词修正/空格清理）投递摘要，避免摘要基于原始错字
    const chunk = agentBus.createMessage('transcriber', 'summary', Topics.CHUNK_READY, {
      chunkId: utteranceId, text: display, revision: 1, speakerIndex: block.speakerIndex,
      startTimeMs: block.startTimeMs
    });
    const graph = agentBus.createMessage('transcriber', 'mindmap', Topics.CHUNK_READY, {
      chunkId: utteranceId, text: display
    });
    // 通知编排器：分段到达 → 激活认知 Agent + 防抖存档
    const notify = agentBus.createMessage('transcriber', 'orchestrator', 'chunk.notify', {
      chunkId: utteranceId
    });
    agentBus.dispatchMany([chunk, graph, notify]);
    // 实时校对：先展示原文，云端按上下文纠错后无缝替换（不阻塞）
    this.autoCorrect(block, meetId);
  }

  private autoCorrect(block: UtteranceBlock, meetId: string): void {
    const tail: string = meetingContext.utterances
      .filter((u: UtteranceBlock): boolean => u.utteranceId !== block.utteranceId)
      .slice(-6)
      .map((u: UtteranceBlock): string => u.displayText)
      .join(' ');
    TextCorrector.correct(block.displayText, tail).then((fixed: string): void => {
      if (fixed.length === 0 || fixed === block.displayText) {
        return;
      }
      // 异步校对返回时会议可能已切换/恢复历史：不得把旧会议文本写进新会议
      if ((meetingContext.meeting?.id ?? '') !== meetId) {
        return;
      }
      const current = meetingContext.utterances.find(
        (u: UtteranceBlock): boolean => u.utteranceId === block.utteranceId);
      if (current === undefined || current.userEdited) {
        return;
      }
      const updated: UtteranceBlock = {
        utteranceId: block.utteranceId,
        speakerIndex: block.speakerIndex,
        revision: current.revision + 1,
        machineText: block.machineText,
        displayText: fixed,
        userEdited: false,
        isFinal: block.isFinal,
        startTimeMs: block.startTimeMs,
        endTimeMs: block.endTimeMs,
        language: block.language
      };
      if (block.captureId !== undefined) {
        updated.captureId = block.captureId;
      }
      if (block.engine !== undefined) {
        updated.engine = block.engine;
      }
      if (block.confidence !== undefined) {
        updated.confidence = block.confidence;
      }
      meetingContext.addUtterance(updated);
      const after = meetingContext.utterances.find(
        (u: UtteranceBlock): boolean => u.utteranceId === block.utteranceId);
      if (after === undefined) {
        return;
      }
      block.revision = after.revision;
      block.displayText = after.displayText;
      // 修正完成后重新投递 CHUNK_READY：使用 displayText 并递增 revision，让摘要同步更新
      const chunk = agentBus.createMessage('transcriber', 'summary', Topics.CHUNK_READY, {
        chunkId: block.utteranceId, text: after.displayText, revision: after.revision,
        speakerIndex: block.speakerIndex, startTimeMs: block.startTimeMs
      });
      agentBus.dispatch(chunk).catch((e: Object): void => {
        console.error(`[Transcriber] correction chunk dispatch failed: ${JSON.stringify(e)}`);
      });
      eventBus.emit(Topics.CONTEXT_CHANGED, { transcriptUpdated: true });
    }).catch((e: Error): void => {
      console.error(`[Transcriber] correct failed: ${JSON.stringify(e)}`);
    });
  }
}

/** 说话人分离 Agent：声纹优先，VAD 换人推测兜底 */
export class DiarizationAgent extends AgentBase {
  readonly id: string = 'diarization';
  readonly name: string = '说话人分离Agent';

  private currentSpeaker: number = 0;

  async handle(msg: AgentMessage): Promise<void> {
    if (msg.type === 'transcript.incoming') {
      // 真实说话人来自声纹在线聚类（SpeechAdapter 已在 handleFinal 中赋值）；
      // 这里只做归一与身份切换广播，不再用 %8 轮询编造说话人。
      const identified = (msg.payload['speakerIndex'] as number) ?? -1;
      if (identified >= 0) {
        if (identified !== this.currentSpeaker) {
          this.currentSpeaker = identified;
          eventBus.emit(Topics.SPEAKER_CHANGE, {
            index: identified, reason: 'voiceprint', name: meetingContext.speakerName(identified)
          });
        }
        msg.payload['speakerIndex'] = identified;
      } else {
        msg.payload['speakerIndex'] = this.currentSpeaker;
      }
    }
  }
}

/** 声纹 Agent：注册与识别说话人身份 */
export class VoicePrintAgent extends AgentBase {
  readonly id: string = 'voiceprint';
  readonly name: string = '声纹Agent';

  async handle(msg: AgentMessage): Promise<void> {
    if (msg.type === 'voiceprint.enroll') {
      const index = (msg.payload['speakerIndex'] as number) ?? 0;
      const pcm = msg.payload['pcm'] as ArrayBuffer | undefined;
      if (pcm !== undefined) {
        voicePrintEngine.enroll(index, pcm);
        voicePrintEngine.confirmSpeaker(index, meetingContext.speakerName(index));
        eventBus.emit(Topics.CONTEXT_CHANGED, { voicePrintEnrolled: index });
      }
    }
  }
}

/** 思维图 Agent：从聚合后的摘要要点生成图谱，避免碎词节点；定期做语义合并 */
export class MindMapAgent extends AgentBase {
  readonly id: string = 'mindmap';
  readonly name: string = '思维图Agent';

  private engine: MindMapEngine = new MindMapEngine();

  async handle(msg: AgentMessage): Promise<void> {
    if (msg.type === Topics.SUMMARY_READY) {
      const chunkId: string = (msg.payload['chunkId'] as string) ?? '';
      const summary = meetingContext.summaries.find((s) => s.chunkId === chunkId);
      if (summary === undefined) {
        return;
      }
      const parts: string[] = [summary.topic];
      for (const p of summary.keyPoints.slice(0, 4)) {
        parts.push(p.length > 24 ? p.substring(0, 24) : p);
      }
      const content: string = parts.join('；');
      const frag: KnowledgeFragment = {
        id: `sum_${chunkId}`, source: 'meeting', type: 'doc',
        content: content, embedding: [], createdAt: Date.now()
      };
      const delta: GraphDelta = this.engine.fromKnowledge([frag]);
      meetingContext.applyGraphDelta(delta);
      this.engine.step(0, 0);
    } else if (msg.type === Topics.MULTIMODAL_READY) {
      const text: string = (msg.payload['text'] as string) ?? '';
      if (text.length === 0) {
        return;
      }
      const frag: KnowledgeFragment = {
        id: (msg.payload['chunkId'] as string) ?? IdUtil.next('frag'),
        source: 'upload', type: 'doc', content: text, embedding: [], createdAt: Date.now()
      };
      const delta: GraphDelta = this.engine.fromKnowledge([frag]);
      meetingContext.applyGraphDelta(delta);
    } else if (msg.type === 'graph.merge') {
      // 引擎内部节点列表需先与黑板同步，否则合并永远作用于空集合（语义合并按钮无效果）
      this.engine.setNodes(meetingContext.graphNodes);
      const delta: GraphDelta = this.engine.mergeSimilar(0.82);
      meetingContext.applyGraphDelta(delta);
    }
  }
}

export function createPerceptionAgents(): AgentBase[] {
  return [
    new PerceptionAgent(), new TranscriberAgent(), new DiarizationAgent(),
    new VoicePrintAgent(), new MindMapAgent()
  ];
}
