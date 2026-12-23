// Agent 统一注册中心：声明每个 Agent 的订阅/产出主题，编排器据此路由。
import { AgentStatus } from '../data/Models';
import { AgentBase } from './AgentBase';
import { agentBus } from './AgentBus';
import { Topics } from '../common/EventBus';
import { Orchestrator } from './Orchestrator';
import { SummaryAgent, ActionAgent, CriticAgent, DeliveryAgent, DigestAgent } from './impl/CognitiveAgents';
import { IntentAgent, InteractionAgent, MultimodalAgent, VideoDirectorAgent } from './impl/InteractiveAgents';
import { createPerceptionAgents } from './impl/PerceptionAgents';
import { NarrationAgent } from '../video/NarrationAgent';
import { SummaryExportAgent } from '../export/SummaryExportAgent';
import { RendererAgent, VideoAssemblyAgent } from '../video/RemotionRenderer';
import { VisionAgent } from './impl/VisionAgent';

function reg(agent: AgentBase, subscribes: string[], produces: string[]): void {
  agentBus.register(
    {
      id: agent.id,
      name: agent.name,
      priority: 5,
      subscribes: subscribes,
      produces: produces,
      status: AgentStatus.IDLE
    },
    async (msg): Promise<void> => { await agent.handle(msg); },
    (): boolean => agent.isAlive()
  );
}

let registered: boolean = false;

/** 应用启动时调用一次 */
export function registerAllAgents(): void {
  if (registered) {
    return;
  }
  registered = true;

  reg(new Orchestrator(), [
    Topics.MEETING_START, Topics.MEETING_STOP, Topics.MEETING_PAUSE,
    Topics.MEETING_RESUME, Topics.MINUTES_FINALIZE, Topics.QA_ALERT,
    Topics.CHUNK_READY, 'chunk.notify', Topics.SUMMARY_READY
  ], [Topics.CONTEXT_CHANGED]);

  const perception: AgentBase[] = createPerceptionAgents();
  reg(perception[0], ['engine.prepare', Topics.AUDIO_FRAME],
    [Topics.ASR_PARTIAL, Topics.VAD_SEGMENT, Topics.CONTEXT_CHANGED]);
  reg(perception[1], ['transcript.incoming'], [Topics.CHUNK_READY]);
  reg(perception[2], [Topics.VAD_SEGMENT, 'transcript.incoming'], [Topics.SPEAKER_CHANGE]);
  reg(perception[3], ['voiceprint.enroll'], [Topics.CONTEXT_CHANGED]);
  reg(perception[4], [Topics.SUMMARY_READY, Topics.MULTIMODAL_READY, 'graph.merge'], [Topics.GRAPH_DELTA]);

  reg(new SummaryAgent(), [
    Topics.CHUNK_READY, 'summary.refresh', Topics.MINUTES_FINALIZE
  ], [Topics.SUMMARY_READY, Topics.MINUTES_READY]);
  reg(new ActionAgent(), [Topics.SUMMARY_READY], [Topics.ACTION_READY]);
  reg(new DigestAgent(), [Topics.MINUTES_READY], [Topics.FINAL_SUMMARY_READY]);
  reg(new SummaryExportAgent(), [Topics.FINAL_SUMMARY_READY], [Topics.SUMMARY_EXPORT_READY]);
  reg(new CriticAgent(), [Topics.ACTION_READY, Topics.MINUTES_READY], [Topics.QA_PASS, Topics.QA_ALERT]);
  reg(new DeliveryAgent(), [Topics.MINUTES_FINALIZE, 'minutes.export'], ['minutes.markdown']);

  reg(new IntentAgent(), ['intent.parse'], [Topics.INTENT_PARSED]);
  reg(new InteractionAgent(), [Topics.INTENT_PARSED], [Topics.INTERACTION_APPLIED]);
  reg(new MultimodalAgent(), [Topics.UPLOAD_FILE], [Topics.MULTIMODAL_READY, Topics.CHUNK_READY]);
  reg(new VideoDirectorAgent(), [Topics.VIDEO_GENERATE], [Topics.STORYBOARD_READY]);
  reg(new VisionAgent(), [Topics.SCREEN_TEXT], [Topics.VISION_READY, Topics.CHUNK_READY]);

  reg(new NarrationAgent(), [Topics.TTS_SYNTHESIZE], [Topics.NARRATION_READY]);
  reg(new RendererAgent(), [Topics.VIDEO_RENDER], [Topics.RENDER_READY]);
  reg(new VideoAssemblyAgent(), [Topics.NARRATION_READY], [Topics.VIDEO_RENDER]);
}
