// Agent 通信总线：事件驱动 + 消息传递 + 黑板共享状态。
// 2026 升级：真正的并行调度器
//   - 全局并发上限（避免无界并发触发 429 / OOM）
//   - 按 Agent 串行（避免同一 Agent 并发写黑板造成竞态/丢失更新）
//   - 有界队列 + 背压（队列满时丢弃最旧任务，保护实时链路）
//   - 单任务超时：超时向调用方 reject，但保留 running 槽位直到原 handler 真正结束
//   - 激活/存活校验：未激活或被 kill 的 Agent 拒绝新消息
//   - 运行指标（inflight / queued / completed / failed / timedOut / dropped）
// 不同 Agent 之间并行执行，同一 Agent 内部顺序执行。

import { AgentMessage, AgentDescriptor, AgentStatus, TraceEntry } from '../data/Models';
import { eventBus, Topics } from '../common/EventBus';
import { IdUtil } from '../common/Throttle';
import { auditLog } from '../security/AuditLog';

type AgentHandler = (msg: AgentMessage) => Promise<void>;

interface SchedJob {
  msg: AgentMessage;
  enqueuedAt: number;
  resolve: () => void;
  reject: (e: Object) => void;
  settled: boolean;
}

interface RegisteredAgent {
  descriptor: AgentDescriptor;
  handler: AgentHandler;
  alive?: () => boolean;
  active: boolean;
  queue: SchedJob[];
  running: boolean;
}

export interface BusMetrics {
  inflight: number;
  queued: number;
  completed: number;
  failed: number;
  timedOut: number;
  dropped: number;
  maxConcurrency: number;
}

function errText(e: Object): string {
  if (e instanceof Error) {
    return e.message.length > 0 ? e.message : e.name;
  }
  if (typeof e === 'string') {
    return e as string;
  }
  if (typeof e === 'object' && e !== null) {
    try {
      const rec: Record<string, Object> = e as Record<string, Object>;
      const msg: Object = rec['message'];
      if (typeof msg === 'string' && (msg as string).length > 0) {
        return msg as string;
      }
    } catch (err) {
      // ignore
    }
  }
  try {
    return JSON.stringify(e);
  } catch (err) {
    return 'unknown error';
  }
}

export class AgentBus {
  private static instance: AgentBus = new AgentBus();
  private agents: Map<string, RegisteredAgent> = new Map();
  private seenMessages: Set<string> = new Set();
  private traces: TraceEntry[] = [];

  private inflight: number = 0;
  private maxConcurrency: number = 8;
  private perAgentQueueCap: number = 512;
  private taskTimeoutMs: number = 60000;

  private completed: number = 0;
  private failed: number = 0;
  private timedOut: number = 0;
  private dropped: number = 0;

  static getInstance(): AgentBus {
    return AgentBus.instance;
  }

  /** 调整全局并发上限（默认 8） */
  setConcurrency(n: number): void {
    if (n > 0) {
      this.maxConcurrency = n;
      this.pump();
    }
  }

  /** 超时阈值（测试/调优用） */
  setTaskTimeout(ms: number): void {
    if (ms > 0) {
      this.taskTimeoutMs = ms;
    }
  }

  /** 注册 Agent（声明订阅/产出，编排器据此路由） */
  register(descriptor: AgentDescriptor, handler: AgentHandler, alive?: () => boolean): void {
    descriptor.status = AgentStatus.IDLE;
    this.agents.set(descriptor.id, {
      descriptor: descriptor,
      handler: handler,
      alive: alive,
      active: true,
      queue: [],
      running: false
    });
    for (const topic of descriptor.subscribes) {
      eventBus.on(topic, (payload: ESObject) => {
        const msg = this.toMessage(topic, descriptor.id, payload);
        // 事件桥接为异步派发，不阻塞 emit 的调用方（音频帧路径安全）
        this.dispatch(msg).catch((e: Object): void => {
          const text: string = errText(e);
          // 未激活/未注册目标属于预期拒绝，避免刷屏
          if (text.indexOf('AGENT_UNAVAILABLE') < 0 && text.indexOf('AGENT_UNKNOWN_TARGET') < 0) {
            console.error(`[AgentBus] bridged dispatch failed: ${text}`);
          }
        });
      });
    }
  }

  /** 编排器激活/停用联动：停用后新消息直接拒绝并清理排队任务 */
  setActive(id: string, active: boolean): void {
    const reg = this.agents.get(id);
    if (reg === undefined) {
      return;
    }
    reg.active = active;
    if (!active) {
      const queued: SchedJob[] = reg.queue;
      reg.queue = [];
      for (const job of queued) {
        if (!job.settled) {
          job.settled = true;
          job.reject(new Error(`AGENT_DEACTIVATED: ${id}`));
        }
      }
    } else {
      this.pump();
    }
  }

  isActive(id: string): boolean {
    const reg = this.agents.get(id);
    return reg !== undefined && reg.active && (reg.alive === undefined || reg.alive());
  }

  /**
   * 投递消息并返回"该消息处理完成"的 Promise。
   * 未知目标、未激活/已死亡目标、handler 异常均 reject 带结构化 message 的 Error。
   */
  dispatch(msg: AgentMessage): Promise<void> {
    const reg = this.agents.get(msg.to);
    if (reg === undefined) {
      return Promise.reject(new Error(`AGENT_UNKNOWN_TARGET: ${msg.to}`));
    }
    if (!reg.active) {
      return Promise.reject(new Error(`AGENT_UNAVAILABLE: ${msg.to} is not active`));
    }
    if (reg.alive !== undefined && !reg.alive()) {
      return Promise.reject(new Error(`AGENT_UNAVAILABLE: ${msg.to} is dead`));
    }
    if (this.seenMessages.has(msg.id)) {
      return Promise.resolve();
    }
    this.seenMessages.add(msg.id);
    if (this.seenMessages.size > 8000) {
      const it: IteratorResult<string> = this.seenMessages.values().next();
      if (!it.done) {
        this.seenMessages.delete(it.value);
      }
    }
    this.appendTrace(msg);
    auditLog.append('AGENT_MSG', msg.from, `to=${msg.to} type=${msg.type} trace=${msg.traceId}`);
    return new Promise<void>((resolve: () => void, reject: (e: Object) => void): void => {
      const job: SchedJob = {
        msg: msg,
        enqueuedAt: Date.now(),
        resolve: resolve,
        reject: reject,
        settled: false
      };
      // 背压：队列满时丢弃最旧任务，优先保障最新实时数据
      if (reg.queue.length >= this.perAgentQueueCap) {
        const droppedJob: SchedJob | undefined = reg.queue.shift();
        this.dropped++;
        if (droppedJob !== undefined && !droppedJob.settled) {
          droppedJob.settled = true;
          droppedJob.resolve();
        }
      }
      reg.queue.push(job);
      this.pump();
    });
  }

  /** 并行扇出：批量入队后立即返回，不等待完成。用于下游多 Agent 同时推进。 */
  dispatchMany(msgs: AgentMessage[]): void {
    for (const m of msgs) {
      this.dispatch(m).catch((e: Object): void => {
        console.error(`[AgentBus] dispatchMany ${m.to}/${m.type} failed: ${errText(e)}`);
      });
    }
  }

  /** 广播给所有订阅某主题的 Agent（事件总线扇出） */
  async broadcast(topic: string, payload: ESObject): Promise<void> {
    eventBus.emit(topic, payload);
  }

  private pump(): void {
    while (this.inflight < this.maxConcurrency) {
      const reg: RegisteredAgent | null = this.pickRunnable();
      if (reg === null) {
        return;
      }
      const job: SchedJob | undefined = reg.queue.shift();
      if (job === undefined) {
        return;
      }
      this.runJob(reg, job);
    }
  }

  /** 在所有"激活、存活、空闲且有排队任务"的 Agent 中选择队首入队最早者，保证公平 FIFO */
  private pickRunnable(): RegisteredAgent | null {
    let best: RegisteredAgent | null = null;
    let bestAt: number = Number.MAX_SAFE_INTEGER;
    this.agents.forEach((reg: RegisteredAgent) => {
      if (!reg.active || reg.running || reg.queue.length === 0) {
        return;
      }
      if (reg.alive !== undefined && !reg.alive()) {
        return;
      }
      const at: number = reg.queue[0].enqueuedAt;
      if (at < bestAt) {
        bestAt = at;
        best = reg;
      }
    });
    return best;
  }

  private runJob(reg: RegisteredAgent, job: SchedJob): void {
    reg.running = true;
    this.inflight++;
    reg.descriptor.status = AgentStatus.WORKING;
    const startedAt: number = Date.now();
    let timedOut: boolean = false;
    let released: boolean = false;
    eventBus.emit(Topics.AGENT_PROGRESS, {
      agent: reg.descriptor.id, name: reg.descriptor.name, phase: 'running'
    });

    let work: Promise<void>;
    try {
      work = reg.handler(job.msg);
      if (work === undefined || work === null) {
        work = Promise.resolve();
      }
    } catch (e) {
      work = Promise.reject(e);
    }

    // 释放并发槽与 Agent running 标记（幂等，防止超时与 settle 并发重复释放）
    const release = (finalStatus: AgentStatus): void => {
      if (released) {
        return;
      }
      released = true;
      if (this.inflight > 0) {
        this.inflight--;
      }
      reg.running = false;
      if (reg.descriptor.status !== AgentStatus.WAITING) {
        if (finalStatus === AgentStatus.ERROR) {
          reg.descriptor.status = AgentStatus.ERROR;
        } else if (reg.descriptor.status !== AgentStatus.ERROR) {
          reg.descriptor.status = AgentStatus.IDLE;
        }
      }
      this.pump();
    };

    const timerId: number = setTimeout((): void => {
      if (released || timedOut) {
        return;
      }
      timedOut = true;
      this.timedOut++;
      // 超时只拒绝调用方：不释放 running / 并发槽，避免原 handler 后台运行与下一个任务并发写黑板
      const errMsg: string = `AGENT_TIMEOUT: ${reg.descriptor.id} exceeded ${this.taskTimeoutMs}ms`;
      console.error(`[AgentBus] ${job.msg.to} timeout after ${Date.now() - startedAt}ms`);
      if (!job.settled) {
        job.settled = true;
        job.reject(new Error(errMsg));
      }
      eventBus.emit(Topics.QA_ALERT, {
        agentId: job.msg.to,
        error: errMsg,
        traceId: job.msg.traceId
      });
    }, this.taskTimeoutMs);

    work.then((): void => {
      clearTimeout(timerId);
      if (!timedOut) {
        this.completed++;
        eventBus.emit(Topics.AGENT_PROGRESS, {
          agent: reg.descriptor.id, name: reg.descriptor.name, phase: 'done'
        });
      } else {
        console.warn(`[AgentBus] ${job.msg.to} settled late after timeout (${Date.now() - startedAt}ms)`);
      }
      if (!job.settled) {
        job.settled = true;
        job.resolve();
      }
      release(AgentStatus.IDLE);
    }).catch((e: Object): void => {
      clearTimeout(timerId);
      const msg: string = errText(e);
      if (!timedOut) {
        this.failed++;
        reg.descriptor.status = AgentStatus.ERROR;
        eventBus.emit(Topics.AGENT_PROGRESS, {
          agent: reg.descriptor.id, name: reg.descriptor.name, phase: 'error'
        });
        console.error(`[AgentBus] ${job.msg.to} error after ${Date.now() - startedAt}ms: ${msg}`);
        eventBus.emit(Topics.QA_ALERT, {
          agentId: job.msg.to,
          error: msg,
          traceId: job.msg.traceId
        });
        if (!job.settled) {
          job.settled = true;
          job.reject(new Error(msg));
        }
        release(AgentStatus.ERROR);
      } else {
        console.warn(`[AgentBus] ${job.msg.to} late error after timeout: ${msg}`);
        release(AgentStatus.ERROR);
      }
    });
  }

  /** 构造带签名的消息 */
  toMessage(type: string, to: string, payload: ESObject): AgentMessage {
    const id: string = IdUtil.next('msg');
    const traceId: string = IdUtil.next('trace');
    return {
      id: id,
      traceId: traceId,
      type: type,
      version: 1,
      from: 'eventbus',
      to: to,
      payload: payload,
      timestamp: Date.now(),
      signature: this.sign(id, traceId, payload)
    };
  }

  /** 创建发给指定 Agent 的消息 */
  createMessage(from: string, to: string, type: string, payload: ESObject, traceId?: string): AgentMessage {
    const id: string = IdUtil.next('msg');
    const tid: string = traceId ?? IdUtil.next('trace');
    return {
      id: id, traceId: tid, type: type, version: 1,
      from: from, to: to, payload: payload, timestamp: Date.now(),
      signature: this.sign(id, tid, payload)
    };
  }

  /**
   * 消息完整性签名（进程内防误用 / 防重放）。
   * 说明：这是进程内一致性校验，不是密码学身份认证；真实跨进程身份认证
   * 由 AgentPolicy 的短命窄域令牌承担。此处使用 FNV-1a 32 位做快速指纹。
   */
  private sign(id: string, traceId: string, payload: ESObject): string {
    let hash: number = 0x811c9dc5;
    const base: string = `${id}|${traceId}|${JSON.stringify(payload)}`;
    for (let i = 0; i < base.length; i++) {
      hash = hash ^ base.charCodeAt(i);
      hash = (hash * 0x01000193) | 0;
    }
    return `sig_${(hash >>> 0).toString(16)}`;
  }

  private appendTrace(msg: AgentMessage): void {
    let detail: string = '';
    try {
      detail = JSON.stringify(msg.payload) ?? '';
    } catch (e) {
      detail = '[unserializable payload]';
    }
    this.traces.push({
      traceId: msg.traceId, agentId: msg.to, eventType: msg.type,
      timestamp: msg.timestamp, detail: detail,
      checkpoint: undefined
    });
    if (this.traces.length > 4000) {
      this.traces.splice(0, 1000);
    }
    eventBus.emit(Topics.TRACE_APPEND, { traceId: msg.traceId, agentId: msg.to });
  }

  getTraces(): TraceEntry[] {
    return this.traces.slice();
  }

  getAgentStatus(): AgentDescriptor[] {
    const out: AgentDescriptor[] = [];
    this.agents.forEach((reg: RegisteredAgent) => {
      out.push(reg.descriptor);
    });
    return out;
  }

  setAgentStatus(id: string, status: AgentStatus): void {
    const reg = this.agents.get(id);
    if (reg !== undefined) {
      reg.descriptor.status = status;
    }
  }

  /** 运行指标：用于设置页/可观测性面板展示并行健康度 */
  getMetrics(): BusMetrics {
    let queued: number = 0;
    this.agents.forEach((reg: RegisteredAgent) => {
      queued += reg.queue.length;
    });
    return {
      inflight: this.inflight,
      queued: queued,
      completed: this.completed,
      failed: this.failed,
      timedOut: this.timedOut,
      dropped: this.dropped,
      maxConcurrency: this.maxConcurrency
    };
  }
}

export const agentBus: AgentBus = AgentBus.getInstance();
