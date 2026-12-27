// Agent 基类：统一上下文、置信度、kill switch、工具调用入口。
import { AgentMessage, AgentStatus } from '../data/Models';
import { agentBus } from './AgentBus';
import { meetingContext } from './MeetingContext';
import {
  DeepSeekAdapter, ChatMessage, ToolDefinition, ToolCall, ToolCallResult
} from '../adapters/DeepSeekAdapter';
import { agentPolicy, Capability } from '../security/AgentPolicy';
import { auditLog } from '../security/AuditLog';

export const TOOL_MEETING_SEARCH: string = 'meeting_search';

interface MeetingSearchProp {
  type: string;
  description: string;
}

interface MeetingSearchProperties {
  query: MeetingSearchProp;
}

interface MeetingSearchParams {
  type: string;
  properties: MeetingSearchProperties;
  required: string[];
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

export abstract class AgentBase {
  abstract readonly id: string;
  abstract readonly name: string;
  readonly priority: number = 5;
  private killed: boolean = false;

  /** kill switch（OWASP ASI10）：与 AgentBus 调度联动，立即拒绝新消息 */
  kill(): void {
    this.killed = true;
    agentBus.setActive(this.id, false);
    agentBus.setAgentStatus(this.id, AgentStatus.ERROR);
  }

  revive(): void {
    this.killed = false;
    agentBus.setActive(this.id, true);
    agentBus.setAgentStatus(this.id, AgentStatus.IDLE);
  }

  isAlive(): boolean {
    return !this.killed;
  }

  protected get ctx() {
    return meetingContext;
  }

  protected llm(): DeepSeekAdapter {
    return DeepSeekAdapter.getInstance();
  }

  protected systemMessage(prompt: string): ChatMessage[] {
    return [{ role: 'system', content: prompt }];
  }

  /** 内置安全工具定义（本地执行，不产生出站请求） */
  protected builtinTools(): ToolDefinition[] {
    const params: MeetingSearchParams = {
      type: 'object',
      properties: {
        query: {
          type: 'string',
          description: '检索关键词'
        }
      },
      required: ['query']
    };
    const tool: ToolDefinition = {
      type: 'function',
      function: {
        name: TOOL_MEETING_SEARCH,
        description: '在当前会议逐字稿/摘要/纪要中检索关键词，返回带说话人与出处的匹配片段',
        parameters: params as Object
      }
    };
    return [tool];
  }

  /** 本地执行白名单工具；未知工具返回明确错误文本 */
  protected async executeToolCall(call: ToolCall): Promise<string> {
    if (call.name !== TOOL_MEETING_SEARCH) {
      return `TOOL_UNKNOWN: ${call.name}`;
    }
    let query: string = '';
    try {
      const args: Record<string, Object> = JSON.parse(call.arguments ?? '{}') as Record<string, Object>;
      query = ((args['query'] as string) ?? '').trim();
    } catch (e) {
      return `TOOL_BAD_ARGS: ${errText(e as Object)}`;
    }
    if (query.length === 0) {
      return 'TOOL_BAD_ARGS: 缺少 query';
    }
    const hits: string[] = [];
    for (const u of meetingContext.utterances) {
      const text: string = u.displayText.length > 0 ? u.displayText : u.machineText;
      if (text.indexOf(query) >= 0) {
        hits.push(`${meetingContext.speakerName(u.speakerIndex)}：${text}`);
      }
      if (hits.length >= 8) {
        break;
      }
    }
    if (hits.length === 0) {
      return `未在会议记录中找到「${query}」`;
    }
    return hits.join('\n');
  }

  /** 安全工具调用：白名单 + 参数校验 + 代码级策略网关（OWASP ASI01/ASI02 2026） */
  protected async callTools(
    messages: ChatMessage[],
    tools: ToolDefinition[],
    allowed: string[]
  ): Promise<ToolCallResult> {
    const safeTools = tools.filter((t: ToolDefinition) => allowed.indexOf(t.function.name) >= 0);
    if (safeTools.length === 0) {
      return { content: '', toolCalls: [], reasoning: '', usageTokens: 0 };
    }
    // 2026 策略网关：每个工具调用必须在代码中通过最小权限/作用域/速率/边界校验。
    // 拒绝即审计，不靠提示词约束。
    const verified: ToolDefinition[] = [];
    for (const tool of safeTools) {
      const name: string = tool.function.name;
      const verdict = agentPolicy.checkToolCall(this.id, name, 'tool:' + name);
      if (verdict.allowed) {
        verified.push(tool);
      } else {
        auditLog.append('TOOL_BLOCKED', this.id, `${name}: ${verdict.reason}`);
      }
    }
    if (verified.length === 0) {
      return { content: '', toolCalls: [], reasoning: '', usageTokens: 0 };
    }
    return await this.llm().chatWithTools(messages, verified);
  }

  /**
   * 让工具调用真正闭环：调用模型 → 策略校验 → 本地执行工具 → 把结果交回模型生成回答。
   * 策略拒绝或模型未调用工具时返回 null，由调用方走普通对话降级。
   */
  protected async runToolConversation(
    messages: ChatMessage[],
    toolName: string
  ): Promise<string | null> {
    const result: ToolCallResult = await this.callTools(messages, this.builtinTools(), [toolName]);
    if (result.toolCalls.length === 0) {
      return result.content.trim().length > 0 ? result.content : null;
    }
    const outputs: string[] = [];
    for (const call of result.toolCalls) {
      if (call.name !== toolName) {
        continue;
      }
      const out: string = await this.executeToolCall(call);
      auditLog.append('TOOL_CALL', this.id, `${call.name} args=${call.arguments.substring(0, 120)}`);
      outputs.push(out);
    }
    if (outputs.length === 0) {
      return null;
    }
    const followUp: ChatMessage[] = messages.concat([
      { role: 'user', content: `工具检索结果：\n${outputs.join('\n')}\n请仅依据以上结果回答，先给结论再给依据；结果不足时明确说明。` }
    ]);
    try {
      const answer: string = await this.llm().chat(followUp);
      return answer.trim().length > 0 ? answer : null;
    } catch (e) {
      console.error(`[AgentBase] tool follow-up failed: ${errText(e as Object)}`);
      return outputs.join('\n');
    }
  }

  /** 记录决策理由（可追溯"为什么" / ASI09） */
  protected auditDecision(decision: string, reason: string, sourceIds: string[]): void {
    auditLog.appendDecision(this.id, decision, reason, sourceIds);
  }

  /** 声明会话能力面（Meta Rule of Two：三类能力最多同时两类） */
  protected declareCapability(cap: Capability): boolean {
    return agentPolicy.declareCapability(cap).allowed;
  }

  abstract handle(msg: AgentMessage): Promise<void>;
}
