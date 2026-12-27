// 交互提交主流程：先调用桌面犀照 /intent/resolve 语义解析（主判定）；
// 命中 command/sequence 时按映射表执行（权限校验 + 高风险确认 + 不支持/未知拒绝）；
// chat/空命令交给原 AI 对话链路；调用失败/超时/未配置时回退本地 CommandBus（离线规则模式），未命中再走 AI。
import { commandBus, PendingAction, RouteResult } from './CommandBus';
import { PermSource } from './CommandPermissions';
import { isConfirmWord, isCancelWord } from './CommandTypes';
import { ensureBuiltinCommands } from './CommandActions';
import {
  intentClient,
  IntentRequestContext,
  IntentResult,
  IntentCommand,
  INTENT_MAX_TEXT_CHARS
} from './IntentClient';
import { MappedCommand, mapIntentCommand } from './IntentMap';
import { stepReporter } from '../common/StepReporter';

export interface FlowOutcome {
  handled: boolean;
  reply: string;
  toAI: boolean;
  isCmd: boolean;
}

class StepEntry {
  executable: boolean = false;
  needConfirm: boolean = false;
  reply: string = '';
  plan: MappedCommand | null = null;
}

function fallbackErrorResult(error: string): IntentResult {
  return {
    ok: false, requestId: '', intent: '', commands: [], reply: '', confidence: 0,
    mode: '', error: error, status: 0, unauthorized: false
  };
}

function errText(e: Object): string {
  if (e instanceof Error) {
    return e.message;
  }
  try {
    const s: string = JSON.stringify(e);
    return s !== undefined && s !== null ? s : `${e}`;
  } catch (err) {
    return `${e}`;
  }
}

export class IntentFlowImpl {
  async submit(text: string, source: PermSource, ctx: IntentRequestContext): Promise<FlowOutcome> {
    ensureBuiltinCommands();
    const trimmed: string = text.trim();
    if (trimmed.length === 0) {
      return this.outcome(false, '', false, false);
    }
    if (trimmed.length > INTENT_MAX_TEXT_CHARS) {
      return this.outcome(true,
        `输入过长（${trimmed.length} 字符，最多 ${INTENT_MAX_TEXT_CHARS} 字符），请精简后再试。`, false, true);
    }
    // 待确认状态优先：确认/取消直接处理；其他输入放弃旧待确认后继续新解析
    if (commandBus.hasPending()) {
      if (isConfirmWord(trimmed) || isCancelWord(trimmed)) {
        const r: RouteResult = commandBus.route(trimmed, source);
        return this.outcome(r.handled, r.reply, false, true);
      }
      commandBus.clearPending();
    }
    let res: IntentResult;
    try {
      res = await intentClient.resolve(trimmed, source, ctx);
    } catch (e) {
      res = fallbackErrorResult(`语义解析失败：${errText(e as Object)}`);
    }
    if (!res.ok) {
      return this.fallbackLocal(trimmed, source, res);
    }
    if (res.intent === 'chat' || res.intent === 'query' || res.commands.length === 0) {
      // 问答/闲聊/查询：交给原 AI 对话链路（仅触发一次）
      return this.outcome(false, '', true, false);
    }
    return this.executeCommands(res, trimmed, source);
  }

  private executeCommands(res: IntentResult, rawText: string, source: PermSource): FlowOutcome {
    const fallbackPrefix: string = res.mode === 'fallback' ? '【离线规则模式】' : '';
    const entries: StepEntry[] = [];
    const cmds: IntentCommand[] = res.commands;
    let anyConfirm: boolean = false;
    for (let i: number = 0; i < cmds.length; i++) {
      const plan: MappedCommand = mapIntentCommand(cmds[i], source, rawText);
      const entry: StepEntry = new StepEntry();
      entry.plan = plan;
      if (plan.kind !== 'exec') {
        entry.executable = false;
        entry.reply = plan.reply.length > 0 ? plan.reply : `无法执行指令：${plan.commandId}`;
        entries.push(entry);
        continue;
      }
      const deny: string = plan.precheck !== null ? plan.precheck(source) : '';
      if (deny.length > 0) {
        entry.executable = false;
        entry.reply = deny;
        entries.push(entry);
        continue;
      }
      entry.executable = true;
      entry.needConfirm = plan.needConfirm;
      if (plan.needConfirm) {
        anyConfirm = true;
      }
      entries.push(entry);
    }
    if (anyConfirm) {
      const lines: string[] = [];
      const pendingActions: PendingAction[] = [];
      let confirmNo: number = 0;
      for (let i: number = 0; i < entries.length; i++) {
        const e: StepEntry = entries[i];
        if (e.executable && e.plan !== null) {
          confirmNo++;
          pendingActions.push(this.toPendingAction(e.plan));
          const paramsText: string = e.plan.paramsText.length > 0 ? e.plan.paramsText : '{}';
          lines.push(`${confirmNo}. 意图：${e.plan.title}（${e.plan.commandId}）｜目标：${e.plan.target}｜参数：${paramsText}`);
        } else if (e.reply.length > 0) {
          lines.push(e.reply);
        }
      }
      const summary: string = lines.join('\n');
      const firstId: string = pendingActions.length > 0 ? pendingActions[0].cmdId : '';
      commandBus.setPendingGroup(pendingActions, firstId, summary, fallbackPrefix);
      const confirmReply: string = `以下指令需要确认（15 秒内说“确认执行”，说“取消”放弃）：\n${summary}`;
      const reply: string = fallbackPrefix.length > 0 ? `${fallbackPrefix}${confirmReply}` : confirmReply;
      return this.outcome(true, reply, false, true);
    }
    const out: string[] = [];
    for (let i: number = 0; i < entries.length; i++) {
      const e: StepEntry = entries[i];
      if (!e.executable || e.plan === null) {
        out.push(e.reply);
        continue;
      }
      out.push(this.runPlan(e.plan, source));
    }
    let reply: string = out.length > 0 ? out.join('\n') : '未识别到可执行指令。';
    if (fallbackPrefix.length > 0) {
      reply = `${fallbackPrefix}${reply}`;
    }
    return this.outcome(true, reply, false, true);
  }

  private toPendingAction(plan: MappedCommand): PendingAction {
    const display: string = `意图：${plan.title}｜目标：${plan.target}｜参数：${plan.paramsText}`;
    const action: PendingAction = {
      cmdId: plan.commandId,
      title: plan.title,
      display: display,
      run: (confirmSource: PermSource): string => this.runPlan(plan, confirmSource)
    };
    return action;
  }

  private runPlan(plan: MappedCommand, source: PermSource): string {
    try {
      if (plan.precheck !== null) {
        const d: string = plan.precheck(source);
        if (d.length > 0) {
          return d;
        }
      }
      if (plan.run === null) {
        return `指令 ${plan.commandId} 暂无可用执行器。`;
      }
      const r: string = plan.run(source);
      const di: Record<string, Object> = {};
      di['action'] = plan.commandId;
      di['title'] = plan.title;
      di['target'] = plan.target;
      di['source'] = `${source}`;
      stepReporter.step('command', plan.commandId, undefined, undefined, 'ok', di);
      return r.length > 0 ? r : '已执行。';
    } catch (e) {
      const di: Record<string, Object> = {};
      di['action'] = plan.commandId;
      di['source'] = `${source}`;
      stepReporter.step('command', plan.commandId, undefined, undefined, 'failed', di);
      return `指令执行失败：${errText(e as Object)}`;
    }
  }

  private fallbackLocal(text: string, source: PermSource, res: IntentResult): FlowOutcome {
    const routed: RouteResult = commandBus.route(text, source);
    if (routed.handled) {
      let notice: string = '【离线规则模式】未连接犀照语义服务';
      if (res.unauthorized) {
        notice += '（桌面同步令牌校验失败，请在 设置 → 同步与令牌 重新配置）';
      }
      const reply: string = `${notice}，已按本地规则处理：${routed.reply}`;
      return this.outcome(true, reply, false, true);
    }
    return this.outcome(false, '', true, false);
  }

  private outcome(handled: boolean, reply: string, toAI: boolean, isCmd: boolean): FlowOutcome {
    return { handled: handled, reply: reply, toAI: toAI, isCmd: isCmd };
  }
}

export const intentFlow: IntentFlowImpl = new IntentFlowImpl();
