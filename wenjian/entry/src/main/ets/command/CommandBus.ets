// 统一指令总线：注册表 + 权重路由 + 权限校验 + 高风险二次确认 + 15 秒待确认超时。
// 支持两类待确认：本地单条指令（离线/兜底）与桌面语义解析返回的指令组（按顺序执行/取消）。
import {
  CmdDef,
  MatchResult,
  matchCommand,
  isConfirmWord,
  isCancelWord
} from './CommandTypes';
import {
  PermAction,
  PermSource,
  commandPermissions,
  permissionActionLabel,
  permActionForScope,
  sourceLabel
} from './CommandPermissions';
import { stepReporter } from '../common/StepReporter';

export interface RouteResult {
  handled: boolean;
  cmdId: string;
  reply: string;
  needConfirm: boolean;
}

export type CmdRunner = (def: CmdDef, input: string, source: PermSource) => string;

/** 语义意图确认后的单个可执行动作（执行前由 run 内部再次校验权限） */
export type PendingRun = (source: PermSource) => string;

export interface PendingAction {
  cmdId: string;
  title: string;
  display: string;
  run: PendingRun;
}

interface PendingState {
  cmdId: string;
  input: string;
  expiresAt: number;
  actions: PendingAction[] | null;
  summary: string;
  prefix: string;
}

export const PENDING_TTL_MS: number = 15000;
export const PERM_GROUP: string = '权限';

export class CommandBusImpl {
  private defs: CmdDef[] = [];
  private runners: Map<string, CmdRunner> = new Map();
  private pending: PendingState | null = null;

  register(def: CmdDef, runner: CmdRunner): void {
    for (let i: number = 0; i < this.defs.length; i++) {
      if (this.defs[i].id === def.id) {
        this.defs[i] = def;
        this.runners.set(def.id, runner);
        return;
      }
    }
    this.defs.push(def);
    this.runners.set(def.id, runner);
  }

  defsList(): CmdDef[] {
    return this.defs.slice();
  }

  findDef(id: string): CmdDef | null {
    for (let i: number = 0; i < this.defs.length; i++) {
      if (this.defs[i].id === id) {
        return this.defs[i];
      }
    }
    return null;
  }

  clearPending(): void {
    this.pending = null;
  }

  hasPending(): boolean {
    return this.pendingAlive() !== null;
  }

  pendingCmdId(): string {
    const p: PendingState | null = this.pendingAlive();
    return p === null ? '' : p.cmdId;
  }

  pendingSummary(): string {
    const p: PendingState | null = this.pendingAlive();
    return p === null ? '' : p.summary;
  }

  /** 记录语义意图指令组待确认（整组按序执行；下一次确认/取消处理，15 秒过期） */
  setPendingGroup(actions: PendingAction[], firstCmdId: string, summary: string, prefix: string): void {
    this.pending = {
      cmdId: firstCmdId,
      input: '',
      expiresAt: Date.now() + PENDING_TTL_MS,
      actions: actions.slice(),
      summary: summary,
      prefix: prefix
    };
  }

  private pendingAlive(): PendingState | null {
    const p: PendingState | null = this.pending;
    if (p === null) {
      return null;
    }
    if (Date.now() > p.expiresAt) {
      this.pending = null;
      return null;
    }
    return p;
  }

  route(text: string, source: PermSource): RouteResult {
    const trimmed: string = text.trim();
    if (trimmed.length === 0) {
      return this.result(false, '', '', false);
    }
    // 1. 待确认状态优先：确认/取消/其他输入分别处理
    const pending: PendingState | null = this.pendingAlive();
    if (pending !== null) {
      if (isConfirmWord(trimmed)) {
        this.pending = null;
        if (pending.actions !== null) {
          return this.executeGroup(pending, source);
        }
        return this.execCommand(pending.cmdId, pending.input, source);
      }
      if (isCancelWord(trimmed)) {
        this.pending = null;
        return this.result(true, '', '已取消执行。', false);
      }
      // 其他输入视为放弃旧待确认，继续按新指令路由
      this.pending = null;
    }
    // 2. 权重匹配
    const match: MatchResult | null = matchCommand(trimmed, this.defs);
    if (match === null) {
      return this.result(false, '', '', false);
    }
    const def: CmdDef = match.def;
    // 3. 执行前权限校验（权限管理组自身在 runner 内做防锁死校验）
    const denied: RouteResult | null = this.checkPermission(def, source);
    if (denied !== null) {
      return denied;
    }
    // 4. 高风险二次确认
    if (def.needConfirm) {
      this.pending = {
        cmdId: def.id,
        input: trimmed,
        expiresAt: Date.now() + PENDING_TTL_MS,
        actions: null,
        summary: '',
        prefix: ''
      };
      return this.result(
        true,
        def.id,
        `请说“确认执行 ${def.title}”（15 秒内有效，说“取消”放弃）`,
        true
      );
    }
    return this.execCommand(def.id, trimmed, source);
  }

  /** 按已注册指令 id 执行（语义意图映射到本地指令时复用权限校验/待确认后的真实执行器） */
  executeById(cmdId: string, input: string, source: PermSource): RouteResult {
    return this.execCommand(cmdId, input, source);
  }

  private executeGroup(pending: PendingState, source: PermSource): RouteResult {
    const actions: PendingAction[] = pending.actions !== null ? pending.actions : [];
    const replies: string[] = [];
    for (let i: number = 0; i < actions.length; i++) {
      const act: PendingAction = actions[i];
      let reply: string = '';
      try {
        reply = act.run(source);
      } catch (e) {
        reply = `指令执行失败：${CommandBusImpl.errText(e as Object)}`;
        console.error(`[CommandBus] group ${act.cmdId} failed`);
      }
      if (reply.length > 0) {
        replies.push(reply);
      }
    }
    let body: string = replies.length > 0 ? replies.join('\n') : '已执行。';
    if (pending.prefix.length > 0) {
      body = `${pending.prefix}${body}`;
    }
    const firstId: string = actions.length > 0 ? actions[0].cmdId : pending.cmdId;
    return this.result(true, firstId, body, false);
  }

  private checkPermission(def: CmdDef, source: PermSource): RouteResult | null {
    if (def.group === PERM_GROUP) {
      return null;
    }
    const action: PermAction = permActionForScope(def.scope);
    if (commandPermissions.isAllowed(source, action)) {
      return null;
    }
    return this.result(
      true,
      def.id,
      `当前${sourceLabel(source)}来源的「${permissionActionLabel(action)}」权限已关闭，请在 设置 → 交互权限 中开启。`,
      false
    );
  }

  private execCommand(cmdId: string, input: string, source: PermSource): RouteResult {
    const def: CmdDef | null = this.findDef(cmdId);
    if (def === null) {
      return this.result(false, '', '', false);
    }
    const denied: RouteResult | null = this.checkPermission(def, source);
    if (denied !== null) {
      return denied;
    }
    const runner: CmdRunner | undefined = this.runners.get(cmdId);
    if (runner === undefined) {
      return this.result(false, '', '', false);
    }
    let reply: string = '';
    let execOk: boolean = true;
    try {
      reply = runner(def, input, source);
    } catch (e) {
      execOk = false;
      reply = `指令执行失败：${CommandBusImpl.errText(e as Object)}`;
      console.error(`[CommandBus] ${cmdId} failed: ${reply}`);
    }
    const d: Record<string, Object> = {};
    d['action'] = def.id;
    d['title'] = def.title;
    d['source'] = `${source}`;
    d['inputLength'] = input.length;
    stepReporter.step('command', def.id, undefined, undefined, execOk ? 'ok' : 'failed', d);
    return this.result(true, def.id, reply, false);
  }

  private result(handled: boolean, cmdId: string, reply: string, needConfirm: boolean): RouteResult {
    return { handled: handled, cmdId: cmdId, reply: reply, needConfirm: needConfirm };
  }

  private static errText(e: Object): string {
    if (e instanceof Error) {
      return e.message;
    }
    try {
      return JSON.stringify(e);
    } catch (err) {
      return `${e}`;
    }
  }
}

export const commandBus: CommandBusImpl = new CommandBusImpl();
