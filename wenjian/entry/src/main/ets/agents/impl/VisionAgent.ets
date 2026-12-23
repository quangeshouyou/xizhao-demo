// 视觉理解 Agent：接收大屏/白板 OCR 文本，写入知识库，并分发给摘要与思维图。
// 职责单一：所有视觉输入都经此进入黑板，避免 UI 直接改其他 Agent 的状态。
import { AgentBase } from '../AgentBase';
import { AgentMessage } from '../../data/Models';
import { meetingContext } from '../MeetingContext';
import { agentBus } from '../AgentBus';
import { eventBus, Topics } from '../../common/EventBus';

export class VisionAgent extends AgentBase {
  readonly id: string = 'vision';
  readonly name: string = '视觉理解Agent';

  async handle(msg: AgentMessage): Promise<void> {
    if (msg.type !== Topics.SCREEN_TEXT) {
      return;
    }
    const text: string = (msg.payload['text'] as string) ?? '';
    const clean: string = text.trim();
    if (clean.length === 0) {
      return;
    }
    const chunkId: string = (msg.payload['chunkId'] as string) ?? `screen_${Date.now()}`;
    meetingContext.addKnowledge({
      id: chunkId,
      source: 'screen',
      type: 'doc',
      content: clean,
      embedding: [],
      createdAt: Date.now()
    });
    eventBus.emit(Topics.VISION_READY, { chunkId: chunkId, text: clean });
    agentBus.dispatchMany([
      agentBus.createMessage(this.id, 'summary', Topics.CHUNK_READY, {
        chunkId: chunkId, text: clean, revision: 1
      }),
      agentBus.createMessage(this.id, 'mindmap', Topics.CHUNK_READY, {
        chunkId: chunkId, text: clean
      })
    ]);
  }
}
