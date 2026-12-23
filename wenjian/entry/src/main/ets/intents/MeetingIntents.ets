// HMAF / Intents Kit 意图路由：insight_intent.json 中声明的三个意图在此分发到多 Agent 系统。
// 意图可由小艺 / 系统意图框架通过 Want 触发，也可由应用内直接调用。
import { agentBus } from '../agents/AgentBus';
import { meetingContext } from '../agents/MeetingContext';
import { Topics } from '../common/EventBus';

export interface IntentResult {
  code: number;
  message: string;
}

export async function executeMeetingIntent(
  name: string,
  params: ESObject
): Promise<IntentResult> {
  switch (name) {
    // 与 resources/base/profile/insight_intent.json 中 intentName 一致；兼容旧前缀命名
    case 'StartMeeting':
    case 'MeetingMaster_StartMeeting': {
      const title: string = ((params['meetingTitle'] as string) ?? (params['title'] as string) ?? '新会议');
      const domain: string = (params['domain'] as string) ?? 'general';
      const msg = agentBus.createMessage('intent', 'orchestrator', Topics.MEETING_START, {
        title: title, domain: domain
      });
      await agentBus.dispatch(msg);
      return { code: 0, message: '会议已启动' };
    }
    case 'GenerateMinutes':
    case 'MeetingMaster_GenerateMinutes': {
      const msg = agentBus.createMessage('intent', 'orchestrator', Topics.MINUTES_FINALIZE, {});
      await agentBus.dispatch(msg);
      return { code: 0, message: '纪要生成中' };
    }
    case 'QueryActions':
    case 'MeetingMaster_QueryActions': {
      const items = meetingContext.actionItems;
      const summary = items.map((a, i: number) => `${i + 1}. ${a.description}（${a.ownerName}）`).join('\n');
      return { code: 0, message: summary.length > 0 ? summary : '暂无待办' };
    }
    default:
      return { code: -1, message: '未知意图' };
  }
}
