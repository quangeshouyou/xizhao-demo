// 旁白 Agent：为分镜生成旁白文本并回灌时长（音画同步）。
// 不进行任何语音合成：闻简语音输出统一走豆包 Seeduplex 3.0 全双工实时语音（DuplexRealtimeVoice），
// 成片旁白以字幕/文本方式呈现（audioUri 为空，不生成音频文件）。
import { AgentMessage } from '../data/Models';
import { AgentBase } from '../agents/AgentBase';
import { meetingContext } from '../agents/MeetingContext';
import { eventBus, Topics } from '../common/EventBus';

export interface NarrationResult {
  sceneId: string;
  audioUri: string;
  durationMs: number;
}

export class NarrationAgent extends AgentBase {
  readonly id: string = 'narration';
  readonly name: string = '旁白编排Agent';

  private results: NarrationResult[] = [];

  async handle(msg: AgentMessage): Promise<void> {
    if (msg.type !== Topics.TTS_SYNTHESIZE) {
      return;
    }
    const text: string = (msg.payload['text'] as string) ?? '';
    const sceneId: string = (msg.payload['sceneId'] as string) ?? '';
    if (text.length === 0) {
      return;
    }

    /* 不合成音频：仅按字幕文本估算时长 */
    const audioUri: string = '';
    const durationMs: number = this.estimateDuration(text);

    this.results.push({ sceneId: sceneId, audioUri: audioUri, durationMs: durationMs });

    // 时长回灌：按旁白文本估算时长修正场景边界，保证字幕与画面同步
    const storyboard = meetingContext.storyboard;
    if (storyboard !== null) {
      const scene = storyboard.scenes.find((s) => s.sceneId === sceneId);
      if (scene !== undefined) {
        scene.endSec = scene.startSec + durationMs / 1000;
        let prevEnd: number = scene.endSec;
        for (let i = storyboard.scenes.indexOf(scene) + 1; i < storyboard.scenes.length; i++) {
          // 依次顺延：每个后续场景从上一个场景的结束时间开始，避免全部重叠到同一时刻
          storyboard.scenes[i].startSec = prevEnd;
          storyboard.scenes[i].endSec = prevEnd +
            this.estimateDuration(storyboard.scenes[i].narration) / 1000;
          prevEnd = storyboard.scenes[i].endSec;
        }
      }
    }

    eventBus.emit(Topics.NARRATION_READY, {
      sceneId: sceneId, audioUri: audioUri, durationMs: durationMs
    });
  }

  /** 中文字数估算时长（约 4.5 字/秒） */
  private estimateDuration(text: string): number {
    const seconds: number = Math.max(2, Math.round(text.length / 4.5));
    return seconds * 1000;
  }

  getResults(): NarrationResult[] {
    return this.results.slice();
  }

  reset(): void {
    this.results = [];
  }
}

export const narrationAgent: NarrationAgent = new NarrationAgent();
