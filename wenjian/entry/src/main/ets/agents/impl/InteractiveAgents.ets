// 交互 Agent 群：Intent（意图/会议性质理解）/ Interaction（文字语音文件交互）/
// Multimodal（多模态解析）/ VideoDirector（程序化讲解视频导演）。
import { AgentMessage, UserInteraction, InteractionIntent, InteractionSource, InteractionTarget,
  KnowledgeFragment, Storyboard, VideoScene, GraphDelta, MindNode } from '../../data/Models';
import { AgentBase, TOOL_MEETING_SEARCH } from '../AgentBase';
import { agentBus } from '../AgentBus';
import { meetingContext } from '../MeetingContext';
import { eventBus, Topics } from '../../common/EventBus';
import { DeepSeekAdapter, ChatMessage } from '../../adapters/DeepSeekAdapter';
import { IdUtil } from '../../common/Throttle';

import { LocalModelClient } from '../../ai/LocalModelClient';
import { LocalAnswer } from '../../ai/LocalAnswer';
import { ModelRouter } from '../../ai/ModelRouter';

function extractJsonText(raw: string): string {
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


interface IntentResult {
  intent: string;
  nature: string;
  targetType: string;
  confidence: number;
}

/** 意图与会议性质理解 Agent（第 4.10 节） */
export class IntentAgent extends AgentBase {
  readonly id: string = 'intent';
  readonly name: string = '意图理解Agent';

  async handle(msg: AgentMessage): Promise<void> {
    const text = (msg.payload['text'] as string) ?? '';
    if (text.length === 0) {
      return;
    }
    let result: IntentResult;
    let error: string = '';
    try {
      result = await this.parse(text);
    } catch (e) {
      // LLM 调用失败不得抛到 AgentBus 卡死页面：回退规则解析并附带明确错误
      error = errText(e as Object);
      console.error(`[Intent] parse failed, fallback keyword: ${error}`);
      result = this.keywordParse(text);
    }
    eventBus.emit(Topics.INTENT_PARSED, {
      intent: result.intent, nature: result.nature,
      targetType: result.targetType, confidence: result.confidence,
      rawText: text, error: error
    });
  }

  private async parse(text: string): Promise<IntentResult> {
    const fallback: IntentResult = { intent: 'general', nature: 'general', targetType: 'none', confidence: 0.3 };
    const llm = DeepSeekAdapter.getInstance();
    if (!llm.available()) {
      if (await LocalModelClient.available()) {
        try {
          const raw: string = await LocalModelClient.chat([
            { role: 'system', content:
              '你是意图分类器。输出JSON：{intent,nature,targetType,confidence}。' +
              'intent ∈ add_point|correct|delete|highlight|ask|search|control|change_topic|assign_action|generate_video|general。' +
              'nature ∈ review|client_visit|training|retro|global|sales|general。' +
              'targetType ∈ minutes|mindmap|both|none。只输出JSON。' },
            { role: 'user', content: text }
          ], 0.1);
          const p: IntentResult = JSON.parse(extractJsonText(raw)) as IntentResult;
          if (p.intent !== undefined) {
            return {
              intent: p.intent,
              nature: p.nature ?? 'general',
              targetType: p.targetType ?? 'minutes',
              confidence: p.confidence ?? 0.7
            };
          }
        } catch (e) {
          console.error(`[Intent] local qwen failed: ${JSON.stringify(e)}`);
        }
      }
      return this.keywordParse(text);
    }
    const msgs: ChatMessage[] = [
      { role: 'system', content:
        '你意图分类器。输出JSON：{intent,nature,targetType,confidence}。' +
        'intent ∈ add_point|correct|delete|highlight|ask|search|control|change_topic|assign_action|generate_video|general。' +
        'nature ∈ review|client_visit|training|retro|global|sales|general。' +
        'targetType ∈ minutes|mindmap|both|none。confidence 0-1。只输出JSON。' },
      { role: 'user', content: text }
    ];
    try {
      const r = await llm.chatJson<IntentResult>(msgs,
        '{intent:string,nature:string,targetType:string,confidence:number}');
      return r ?? fallback;
    } catch (e) {
      console.error(`[Intent] cloud failed, fallback keyword: ${errText(e as Object)}`);
      return this.keywordParse(text);
    }
  }

  private keywordParse(text: string): IntentResult {
    let intent: string = 'general';
    if (text.indexOf('重点') >= 0 || text.indexOf('记住') >= 0) intent = 'highlight';
    else if (text.indexOf('删') >= 0) intent = 'delete';
    else if (text.indexOf('改') >= 0 || text.indexOf('修正') >= 0) intent = 'correct';
    else if (text.indexOf('补充') >= 0 || text.indexOf('加') >= 0) intent = 'add_point';
    else if (text.indexOf('视频') >= 0) intent = 'generate_video';
    else if (text.indexOf('开始会议') >= 0 || text.indexOf('结束会议') >= 0 || text.indexOf('暂停') >= 0
      || text.indexOf('继续') >= 0 || text.indexOf('扫描') >= 0 || text.indexOf('看屏') >= 0) intent = 'control';
    else if (text.indexOf('搜索') >= 0 || text.indexOf('查找') >= 0 || text.indexOf('找一下') >= 0
      || text.indexOf('哪句') >= 0 || text.indexOf('谁说过') >= 0 || text.indexOf('提到') >= 0) intent = 'search';
    else if (text.indexOf('?') >= 0 || text.indexOf('？') >= 0 || text.indexOf('吗') >= 0
      || text.indexOf('什么') >= 0 || text.indexOf('怎么') >= 0 || text.indexOf('为什么') >= 0) intent = 'ask';
    let nature: string = 'general';
    if (text.indexOf('评审') >= 0) nature = 'review';
    else if (text.indexOf('客户') >= 0) nature = 'client_visit';
    else if (text.indexOf('培训') >= 0) nature = 'training';
    else if (text.indexOf('复盘') >= 0) nature = 'retro';
    return { intent: intent, nature: nature, targetType: 'minutes', confidence: 0.6 };
  }
}

/** 用户交互 Agent（文字/语音/文件 → 实时更新纪要与思维图） */
export class InteractionAgent extends AgentBase {
  readonly id: string = 'interaction';
  readonly name: string = '用户交互Agent';

  async handle(msg: AgentMessage): Promise<void> {
    const rawText = (msg.payload['rawText'] as string) ?? '';
    const source = ((msg.payload['source'] as string) ?? 'text') as InteractionSource;
    const intent = ((msg.payload['intent'] as string) ?? 'general') as InteractionIntent;
    const targetType = ((msg.payload['targetType'] as string) ?? 'both') as InteractionTarget;
    const intentError = (msg.payload['error'] as string) ?? '';

    const interaction: UserInteraction = {
      id: IdUtil.next('interaction'),
      meetingId: meetingContext.meeting?.id ?? '',
      source: source,
      rawText: rawText,
      intent: intent,
      targetType: targetType,
      parsedPayload: msg.payload,
      applied: false,
      responseText: '',
      timestamp: Date.now()
    };

    let response = '';
    try {
      if (intentError.length > 0 && intent === 'general') {
        response = `意图理解失败（${intentError}），已按通用指令记录。`;
      } else {
        switch (intent) {
          case 'add_point':
          case 'correct':
          case 'highlight':
            response = await this.applyToMinutes(interaction);
            break;
          case 'delete':
            response = this.applyDelete(interaction);
            break;
          case 'assign_action':
            response = this.applyAction(interaction, rawText);
            break;
          case 'generate_video':
            response = '已收到生成讲解视频指令，正在调用视频导演 Agent。';
            eventBus.emit(Topics.VIDEO_GENERATE, { topic: rawText });
            break;
          case 'ask':
            response = await this.answer(rawText);
            break;
          case 'control': {
            const action: string = this.detectAction(rawText);
            eventBus.emit(Topics.UI_COMMAND, { action: action });
            response = action === 'start' ? '已开始会议。' : action === 'stop' ? '已结束会议并生成纪要。'
              : action === 'pause' ? '已暂停。' : action === 'resume' ? '已继续。'
              : action === 'scan' ? '已打开系统相机扫描大屏。' : action === 'continuous' ? '已切换连续看屏。'
              : '未识别到控制动作。';
            break;
          }
          case 'search': {
            const q: string = this.extractSearchQuery(rawText);
            eventBus.emit(Topics.TRANSCRIPT_SEARCH, { query: q });
            response = q.length > 0 ? `已筛选包含“${q}”的发言。` : '请告诉我搜索关键词。';
            break;
          }
          default:
            response = '已记录你的指令。';
        }
      }
    } catch (e) {
      response = `处理失败：${errText(e as Object)}`;
      console.error(`[Interaction] handle failed: ${errText(e as Object)}`);
    }
    interaction.responseText = response;
    interaction.applied = true;
    meetingContext.addInteraction(interaction);
    meetingContext.checkpoint('interaction');
    eventBus.emit(Topics.INTERACTION_APPLIED, {
      response: response, intent: intent, id: interaction.id
    });
  }

  private async applyToMinutes(i: UserInteraction): Promise<string> {
    const fakeId = IdUtil.next('utt_user');
    meetingContext.addUtterance({
      utteranceId: fakeId, speakerIndex: 0, revision: 1,
      machineText: i.rawText, displayText: i.rawText, userEdited: true,
      isFinal: true, startTimeMs: Date.now(), endTimeMs: Date.now(), language: 'zh-CN'
    });
    meetingContext.addManualPoint(i.rawText);
    eventBus.emit(Topics.CHUNK_READY, { chunkId: fakeId, text: i.rawText, revision: 1 });
    this.appendGraphNode(i.rawText, fakeId);
    return `已把「${i.rawText.substring(0, 12)}」加入实时记录，并重算纪要与思维图。`;
  }

  private appendGraphNode(text: string, sourceId: string): void {
    const node: MindNode = {
      id: IdUtil.next('node'), label: text.substring(0, 14), parentId: '',
      confidence: 0.9, sources: [sourceId], isKey: true, x: 0, y: 0
    };
    const delta: GraphDelta = { added: [node], merged: [], removedIds: [] };
    meetingContext.applyGraphDelta(delta);
  }

  private applyDelete(i: UserInteraction): string {
    // 删除：从思维图移除最相关节点
    const keyword = i.rawText.replace(/删|除|掉/g, '').trim();
    const before = meetingContext.graphNodes.length;
    meetingContext.graphNodes = meetingContext.graphNodes.filter(
      (n: MindNode) => n.label.indexOf(keyword) < 0
    );
    const removed = before - meetingContext.graphNodes.length;
    return `已删除 ${removed} 个相关节点。`;
  }

  private applyAction(i: UserInteraction, rawText: string): string {
    // 从文本抽取"谁负责什么"——简化正则，生产走 DeepSeek 结构化抽取
    const ownerMatch = rawText.match(/(?:负责人|由)([\u4e00-\u9fa5]{2,4})/);
    const owner = ownerMatch !== null ? ownerMatch[1] : '待确认';
    const latest = meetingContext.summaries[meetingContext.summaries.length - 1];
    meetingContext.actionItems.push({
      description: rawText, ownerName: owner, dueText: '', confidence: 0.8,
      sourceUtteranceIds: latest !== undefined ? [latest.chunkId] : []
    });
    meetingContext.rebuildLiveMinutes();
    return `已记录待办，负责人：${owner}。`;
  }

  private detectAction(text: string): string {
    if (text.indexOf('结束') >= 0 || text.indexOf('完成') >= 0) { return 'stop'; }
    if (text.indexOf('开始') >= 0) { return 'start'; }
    if (text.indexOf('暂停') >= 0) { return 'pause'; }
    if (text.indexOf('继续') >= 0) { return 'resume'; }
    if (text.indexOf('扫描') >= 0 || text.indexOf('拍') >= 0) { return 'scan'; }
    if (text.indexOf('看屏') >= 0 || text.indexOf('摄像头') >= 0) { return 'continuous'; }
    return 'none';
  }

  private extractSearchQuery(text: string): string {
    let q: string = text;
    const prefixes: string[] = ['帮我搜索', '搜索', '查找', '找一下', '哪句提到', '谁说过', '提到'];
    for (const p of prefixes) {
      q = q.replace(p, '');
    }
    q = q.replace(/[：:，,。？?！!]/g, ' ').trim();
    return q;
  }

  private async answer(rawText: string): Promise<string> {
    const route = ModelRouter.decide('qa');
    const parts: string[] = [];
    const m = meetingContext.minutes;
    if (m !== null) {
      parts.push(`会议概要：${m.overview}`);
      for (const t of m.topics) {
        parts.push(`议题「${t.title}」：${t.keyPoints.join('；')}`);
      }
      for (const d of m.decisions) {
        parts.push(`决议：${d.text}`);
      }
      for (const a of m.actionItems) {
        parts.push(`待办：${a.description}（负责人：${a.ownerName.length > 0 ? a.ownerName : '待确认'}，时间：${a.dueText.length > 0 ? a.dueText : '待定'}）`);
      }
    }
    for (const s of meetingContext.summaries.slice(-6)) {
      parts.push(`片段「${s.topic}」：${s.keyPoints.join('；')}`);
      if (s.decisions.length > 0) {
        parts.push(`片段决议：${s.decisions.join('；')}`);
      }
    }
    for (const k of meetingContext.knowledge.slice(-5)) {
      parts.push(`资料（${k.type}/${k.source}）：${k.content.substring(0, 240)}`);
    }
    if (parts.length === 0) {
      parts.push(`近期原话：${meetingContext.utterances.slice(-24).map((u) => u.displayText).join(' ')}`);
    }
    const ctx: string = parts.join('\n').substring(0, 9000);
    const msgs: ChatMessage[] = [
      { role: 'system', content:
        '你是会议助手。只能依据下面的会议记录回答，先给结论，再给依据（引用议题/决议/待办/原话）。' +
        '记录没有的信息直接说“会议记录中没有提到”，禁止编造。\n\n' + ctx },
      { role: 'user', content: rawText }
    ];
    const llm = DeepSeekAdapter.getInstance();
    if (route.provider === 'DeepSeek' && llm.available()) {
      // 优先走策略网关 + 本地安全工具（meeting_search），失败降级普通对话
      try {
        const toolAnswer: string | null = await this.runToolConversation(msgs, TOOL_MEETING_SEARCH);
        if (toolAnswer !== null) {
          return toolAnswer;
        }
      } catch (e) {
        console.error(`[QA] tool conversation failed: ${errText(e as Object)}`);
      }
      try {
        return await llm.chat(msgs);
      } catch (e) {
        console.error(`[QA] cloud chat failed: ${errText(e as Object)}`);
      }
    }
    if (route.provider === '本地 Qwen') {
      try {
        if (await LocalModelClient.available()) {
          const ans: string = await LocalModelClient.chat(msgs, 0.2);
          if (ans.length > 0) {
            return `${ans}\n\n（本地模型：${route.model}）`;
          }
        }
      } catch (e) {
        console.error(`[QA] local failed: ${errText(e as Object)}`);
      }
    }
    try {
      return await LocalAnswer.answer(rawText);
    } catch (e) {
      console.error(`[QA] local answer failed: ${errText(e as Object)}`);
      return `回答失败：${errText(e as Object)}`;
    }
  }
}

/** 多模态解析 Agent */
export class MultimodalAgent extends AgentBase {
  readonly id: string = 'multimodal';
  readonly name: string = '多模态Agent';

  async handle(msg: AgentMessage): Promise<void> {
    const type = ((msg.payload['type'] as string) ?? 'doc') as 'doc' | 'img' | 'video' | 'audio';
    const content = (msg.payload['content'] as string) ?? '';
    const source = (msg.payload['source'] as string) ?? 'upload';
    if (content.length === 0) {
      return;
    }
    const frag: KnowledgeFragment = {
      id: IdUtil.next('frag'), source: source, type: type, content: content,
      embedding: [], createdAt: Date.now()
    };
    meetingContext.addKnowledge(frag);
    // 注入思维图
    const node: MindNode = {
      id: IdUtil.next('node'), label: content.substring(0, 14), parentId: '',
      confidence: 0.75, sources: [frag.id], isKey: false, x: 0, y: 0
    };
    meetingContext.applyGraphDelta({ added: [node], merged: [], removedIds: [] });
    eventBus.emit(Topics.MULTIMODAL_READY, { fragId: frag.id, type: type });
    eventBus.emit(Topics.CHUNK_READY, { chunkId: frag.id, text: content, revision: 1 });
  }
}

/** 讲解视频导演 Agent（六阶段流水线，第 4.11 节） */
interface StoryboardLlm {
  title?: string;
  style?: string;
  scenes?: VideoScene[];
  bgm?: string;
  durationSec?: number;
}

export class VideoDirectorAgent extends AgentBase {
  readonly id: string = 'video';
  readonly name: string = '讲解视频导演Agent';

  async handle(msg: AgentMessage): Promise<void> {
    if (msg.type !== Topics.VIDEO_GENERATE) {
      return;
    }
    const topic = (msg.payload['topic'] as string) ?? '会议讲解';
    const storyboard = await this.createStoryboard(topic);
    meetingContext.storyboard = storyboard;
    eventBus.emit(Topics.STORYBOARD_READY, { storyboardId: storyboard.id });
    // 逐场：TTS 配音（豆包）→ 时长回灌 → 渲染 → 质检
    for (const scene of storyboard.scenes) {
      const narrationMsg = agentBus.createMessage('video', 'narration', 'tts.synthesize', {
        text: scene.narration, sceneId: scene.sceneId
      });
      await agentBus.dispatch(narrationMsg);
    }
    const renderMsg = agentBus.createMessage('video', 'renderer', 'video.render', {
      storyboardId: storyboard.id
    });
    await agentBus.dispatch(renderMsg);
  }

  private async createStoryboard(topic: string): Promise<Storyboard> {
    const llm = DeepSeekAdapter.getInstance();
    const nature = meetingContext.meetingNature;
    const keyPoints = meetingContext.summaries.flatMap((s) => s.keyPoints).slice(0, 8);
    let scenes: VideoScene[] = [];
    if (llm.available()) {
      const msgs: ChatMessage[] = [
        { role: 'system', content:
          `你是讲解视频分镜导演。为会议内容生成 Storyboard JSON：{title,style,scenes:[{sceneId,narration,visualSpec,animation,transition,startSec,endSec}],bgm,durationSec}。` +
          `会议性质：${nature}。要求：画面有真实设计感与信息层级，禁止简单几何图形凑数；口播用汉字数字读法、不含符号；` +
          `每场口播20-60字；视觉规格要具体（数据图表/决策时间轴/论点流/知识图谱生长）。只输出JSON。` },
        { role: 'user', content: `主题：${topic}\n要点：${keyPoints.join('；')}` }
      ];
      try {
        const r = await llm.chatJson<StoryboardLlm>(msgs,
          '{title:string,style:string,scenes:{sceneId:string,narration:string,visualSpec:string,animation:string,transition:string,startSec:number,endSec:number}[],bgm:string,durationSec:number}');
        if (r !== null) {
          scenes = r.scenes ?? [];
        }
      } catch (e) {
        console.error(`[VideoDirector] storyboard llm failed: ${errText(e as Object)}`);
      }
    }
    if (scenes.length === 0) {
      scenes = this.fallbackScenes(topic, keyPoints);
    }
    return {
      id: IdUtil.next('storyboard'), meetingId: meetingContext.meeting?.id ?? '',
      title: topic, nature: nature, scenes: scenes,
      bgm: 'corporate_ambient', style: 'quantum_glass', durationSec: scenes.length * 12
    };
  }

  private fallbackScenes(topic: string, points: string[]): VideoScene[] {
    const count = Math.max(3, Math.min(6, points.length));
    const scenes: VideoScene[] = [];
    for (let i = 0; i < count; i++) {
      const pt = points[i] ?? `第${i + 1}个要点`;
      scenes.push({
        sceneId: `scene_${i}`,
        narration: `第${i + 1}部分，${pt}。我们来看具体内容。`,
        visualSpec: '深色玻璃拟态卡片+关键信息高亮+动态数据图表',
        animation: 'cards_stagger_in',
        transition: i === 0 ? 'fade' : 'slide',
        startSec: i * 12,
        endSec: (i + 1) * 12
      });
    }
    return scenes;
  }
}

