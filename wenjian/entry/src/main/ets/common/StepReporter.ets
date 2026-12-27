// 闻简全功能步骤上报器：把各功能关键步骤上报到桌面犀照（POST {base}/wenjian/steps）。
// - 设备/会话身份复用 presenceReporter（deviceId/deviceName/sessionId）；
// - 地址与鉴权头复用 presenceTarget / presenceRequest（agentRepo.baseUrl + syncAuthHeaders）；
// - 批量缓冲：约 1.8 秒防抖或满 20 条即发，单批最多 200 条；
// - 失败（离线/网络错误/非 2xx）进入持久化离线队列（应用沙箱文件，原子写 + .bak 恢复），上限 500 条，超出丢最旧；
// - 定时 10 秒节流重试，成功后移除已发送项；按 step_id 去重；
// - 全程静默：不抛出未捕获异常，不阻塞业务；敏感字段名称一律剔除，字符串截断。
import { FileUtil } from './FileUtil';
import { EncryptUtil } from '../data/EncryptUtil';
import {
  presenceReporter,
  presenceRequest,
  presenceTarget,
  PresenceHttpResult,
  PresenceTarget
} from './PresenceReporter';

export const STEP_QUEUE_FILE: string = 'wenjian_steps_queue.json';
const STEP_DEBOUNCE_MS: number = 1800;
const STEP_FLUSH_THRESHOLD: number = 20;
const STEP_MAX_BATCH: number = 200;
const STEP_MAX_QUEUE: number = 500;
const STEP_RETRY_MS: number = 10000;
const STEP_TIMEOUT_MS: number = 5000;
const STEP_MAX_TEXT: number = 300;
const STEP_MAX_REF: number = 200;

const SENSITIVE_KEYS: string[] = [
  'password', 'passwd', 'secret', 'token', 'apikey', 'api_key', 'authorization',
  'cookie', 'credential', 'privatekey', 'private_key', 'voice_text', 'raw_text'
];

function errText(e: Object): string {
  if (e instanceof Error) {
    const msg: string = (e as Error).message;
    return msg.length > 0 ? msg : (e as Error).name;
  }
  return 'error';
}

function truncate(text: string, max: number): string {
  if (text.length <= max) {
    return text;
  }
  return text.substring(0, max);
}

function isSensitiveKey(key: string): boolean {
  const lower: string = key.toLowerCase();
  for (const k of SENSITIVE_KEYS) {
    if (lower.indexOf(k) >= 0) {
      return true;
    }
  }
  return false;
}

function safeToken(raw: string, fallback: string): string {
  const t: string = (raw ?? '').trim();
  if (t.length === 0) {
    return fallback;
  }
  return truncate(t, 80);
}

export class StepReporter {
  private initStarted: boolean = false;
  private initTask: Promise<void> | null = null;
  private initialized: boolean = false;
  private deviceId: string = '';
  private deviceName: string = 'HarmonyOS 设备';
  private sessionId: string = '';
  private seq: number = 0;
  /** 待发送缓冲（内存） */
  private buffer: Record<string, Object>[] = [];
  /** 离线持久化队列 */
  private queue: Record<string, Object>[] = [];
  /** 已持有（队列+缓冲）的 step_id 去重集合 */
  private heldIds: Set<string> = new Set<string>();
  private debounceTimer: number = -1;
  private retryTimer: number = -1;
  private flushing: Promise<void> | null = null;
  /** 鉴权失败/限流冷却截止时间（0 表示正常）；冷却期间数据保留在离线队列，不发请求 */
  private nextAllowedAt: number = 0;

  /** 启动初始化（幂等）：复用 presence 身份，加载离线队列并启动定时重试 */
  init(context: Context): void {
    if (this.initStarted) {
      return;
    }
    this.initStarted = true;
    this.initTask = this.doInit(context);
    this.initTask.catch((e: Object): void => {
      console.error(`[StepReporter] init failed: ${errText(e as Object)}`);
    });
  }

  private async doInit(context: Context): Promise<void> {
    try {
      await presenceReporter.ensureInit(context);
    } catch (e) {
      // presence 初始化失败时仍继续，身份延迟补齐
    }
    this.refreshIdentity();
    this.loadQueueFromDisk();
    this.initialized = true;
    this.startRetryTimer();
    if (this.queue.length > 0 || this.buffer.length > 0) {
      this.scheduleFlush(300);
    }
  }

  private refreshIdentity(): void {
    try {
      const id: string = presenceReporter.getDeviceId();
      if (id.length > 0) {
        this.deviceId = id;
      }
      const name: string = presenceReporter.getDeviceName();
      if (name.length > 0) {
        this.deviceName = name;
      }
      const sid: string = presenceReporter.getSessionId();
      if (sid.length > 0) {
        this.sessionId = sid;
      }
    } catch (e) {
      // 忽略
    }
  }

  /** 上报一条步骤（非阻塞、不抛出） */
  step(feature: string, step: string, caseId?: string, caseTitle?: string, status?: string,
    detail?: Record<string, Object>, refs?: Record<string, string>): void {
    try {
      this.refreshIdentity();
      const now: number = Date.now();
      this.seq = (this.seq + 1) % 1000000;
      const dev: string = this.deviceId.length > 0 ? this.deviceId : 'd_local';
      const stepId: string = `${dev}_${now}_${this.seq}`;
      if (this.heldIds.has(stepId)) {
        return;
      }
      const rec: Record<string, Object> = {};
      rec['step_id'] = stepId;
      rec['device_id'] = this.deviceId;
      rec['device_name'] = this.deviceName;
      rec['session_id'] = this.sessionId;
      rec['case_id'] = truncate((caseId ?? '').trim(), 120);
      rec['case_title'] = truncate((caseTitle ?? '').trim(), 120);
      rec['feature'] = safeToken(feature, 'app');
      rec['step'] = safeToken(step, 'step');
      rec['status'] = safeToken(status ?? 'ok', 'ok');
      rec['detail'] = this.sanitizeDetail(detail);
      rec['refs'] = this.sanitizeRefs(refs);
      rec['created_at'] = now;

      this.heldIds.add(stepId);
      this.buffer.push(rec);
      this.trimOverflow();

      const total: number = this.buffer.length + this.queue.length;
      if (total >= STEP_FLUSH_THRESHOLD) {
        this.scheduleFlush(0);
      } else {
        this.scheduleFlush(STEP_DEBOUNCE_MS);
      }
    } catch (e) {
      // 上报绝不影响业务
    }
  }

  /** 当前待发送总数（缓冲 + 离线队列） */
  getQueueSize(): number {
    return this.buffer.length + this.queue.length;
  }

  /** 立即发送一次（仍受单飞约束，不抛出异常） */
  async flushNow(): Promise<void> {
    if (this.debounceTimer !== -1) {
      clearTimeout(this.debounceTimer);
      this.debounceTimer = -1;
    }
    if (this.flushing !== null) {
      try {
        await this.flushing;
      } catch (e) {
        // 忽略
      }
      return;
    }
    if (!this.initStarted) {
      return;
    }
    if (this.initTask !== null) {
      try {
        await this.initTask;
      } catch (e) {
        // 忽略
      }
    }
    if (!this.initialized) {
      return;
    }
    const p: Promise<void> = this.doFlush();
    this.flushing = p;
    try {
      await p;
    } catch (e) {
      console.error(`[StepReporter] flush error: ${errText(e as Object)}`);
    } finally {
      if (this.flushing === p) {
        this.flushing = null;
      }
    }
  }

  private scheduleFlush(delayMs: number): void {
    if (this.debounceTimer !== -1) {
      if (delayMs > 0) {
        // 已有定时器：仅延后到更早触发
        return;
      }
      clearTimeout(this.debounceTimer);
      this.debounceTimer = -1;
    }
    this.debounceTimer = setTimeout((): void => {
      this.debounceTimer = -1;
      this.flushNow().catch((): void => {
        // 静默
      });
    }, delayMs);
  }

  private startRetryTimer(): void {
    if (this.retryTimer !== -1) {
      return;
    }
    this.retryTimer = setInterval((): void => {
      if (this.queue.length === 0 && this.buffer.length === 0) {
        return;
      }
      this.flushNow().catch((): void => {
        // 静默
      });
    }, STEP_RETRY_MS);
  }

  private sanitizeDetail(detail?: Record<string, Object>): Record<string, Object> {
    const out: Record<string, Object> = {};
    if (detail === undefined || detail === null) {
      return out;
    }
    try {
      const keys: string[] = Object.keys(detail);
      for (const k of keys) {
        if (isSensitiveKey(k)) {
          continue;
        }
        const v: Object | undefined = detail[k];
        if (v === undefined || v === null) {
          continue;
        }
        const t: string = typeof v;
        if (t === 'string') {
          out[k] = truncate(v as string, STEP_MAX_TEXT);
        } else if (t === 'number' || t === 'boolean') {
          out[k] = v;
        } else {
          try {
            out[k] = truncate(JSON.stringify(v), STEP_MAX_TEXT);
          } catch (e) {
            // 跳过不可序列化值
          }
        }
      }
    } catch (e) {
      // 忽略
    }
    return out;
  }

  private sanitizeRefs(refs?: Record<string, string>): Record<string, string> {
    const out: Record<string, string> = {};
    if (refs === undefined || refs === null) {
      return out;
    }
    try {
      const keys: string[] = Object.keys(refs);
      for (const k of keys) {
        if (isSensitiveKey(k)) {
          continue;
        }
        const v: string | undefined = refs[k];
        if (typeof v !== 'string') {
          continue;
        }
        const t: string = v.trim();
        if (t.length > 0) {
          out[k] = truncate(t, STEP_MAX_REF);
        }
      }
    } catch (e) {
      // 忽略
    }
    return out;
  }

  private stepIdOf(rec: Record<string, Object>): string {
    const v: Object | undefined = rec['step_id'];
    return typeof v === 'string' ? v as string : '';
  }

  private rebuildHeldIds(): void {
    this.heldIds = new Set<string>();
    for (const r of this.queue) {
      const id: string = this.stepIdOf(r);
      if (id.length > 0) {
        this.heldIds.add(id);
      }
    }
    for (const r of this.buffer) {
      const id: string = this.stepIdOf(r);
      if (id.length > 0) {
        this.heldIds.add(id);
      }
    }
  }

  /** 超出上限时丢弃最旧记录（不留假数据） */
  private trimOverflow(): void {
    let total: number = this.queue.length + this.buffer.length;
    while (total > STEP_MAX_QUEUE) {
      let dropped: Record<string, Object> | undefined = undefined;
      if (this.queue.length > 0) {
        dropped = this.queue.shift();
      } else if (this.buffer.length > 0) {
        dropped = this.buffer.shift();
      } else {
        break;
      }
      if (dropped !== undefined) {
        const id: string = this.stepIdOf(dropped);
        if (id.length > 0) {
          this.heldIds.delete(id);
        }
      }
      total--;
    }
  }

  private queuePath(): string {
    return FileUtil.filesPath(STEP_QUEUE_FILE);
  }

  private parseQueueText(raw: string): Record<string, Object>[] {
    const out: Record<string, Object>[] = [];
    if (raw.length === 0) {
      return out;
    }
    try {
      const parsed: Object = JSON.parse(raw);
      if (!Array.isArray(parsed)) {
        return out;
      }
      const arr: Object[] = parsed as Object[];
      for (const item of arr) {
        if (typeof item !== 'object' || item === null || Array.isArray(item)) {
          continue;
        }
        const rec: Record<string, Object> = item as Record<string, Object>;
        const id: string = this.stepIdOf(rec);
        if (id.length === 0) {
          continue;
        }
        out.push(rec);
      }
    } catch (e) {
      // 损坏内容忽略
    }
    return out;
  }

  /** 读取队列文本：新格式 AES-GCM 密文解密，旧明文直接兼容 */
  private decodeQueueFile(raw: string): string {
    if (!EncryptUtil.isEncrypted(raw)) {
      return raw;
    }
    try {
      return EncryptUtil.decryptSync(raw);
    } catch (e) {
      console.error('[StepReporter] decrypt queue failed, keep file untouched');
      return '';
    }
  }

  /** 启动加载离线队列：主文件损坏/缺失时尝试 .bak 恢复 */
  private loadQueueFromDisk(): void {
    if (!FileUtil.isReady()) {
      return;
    }
    try {
      const path: string = this.queuePath();
      let loaded: Record<string, Object>[] = [];
      if (FileUtil.exists(path)) {
        try {
          const raw: string = this.decodeQueueFile(FileUtil.readText(path));
          loaded = this.parseQueueText(raw);
        } catch (e) {
          loaded = [];
        }
      }
      if (loaded.length === 0) {
        const bak: string = `${path}.bak`;
        try {
          if (FileUtil.exists(bak)) {
            const bakRaw: string = this.decodeQueueFile(FileUtil.readText(bak));
            const fromBak: Record<string, Object>[] = this.parseQueueText(bakRaw);
            if (fromBak.length > 0) {
              loaded = fromBak;
            }
          }
        } catch (e) {
          // 忽略
        }
      }
      if (loaded.length > 0) {
        loaded.sort((a: Record<string, Object>, b: Record<string, Object>): number => {
          const ta: number = typeof a['created_at'] === 'number' ? a['created_at'] as number : 0;
          const tb: number = typeof b['created_at'] === 'number' ? b['created_at'] as number : 0;
          return ta - tb;
        });
        this.queue = loaded;
        this.trimOverflow();
        this.rebuildHeldIds();
      }
    } catch (e) {
      // 忽略
    }
  }

  private persistQueue(): void {
    if (!FileUtil.isReady()) {
      return;
    }
    try {
      const path: string = this.queuePath();
      const plain: string = JSON.stringify(this.queue);
      // 步骤队列可能含案件标题/证物文件名：加密落盘，加密不可用时不写明文
      if (!EncryptUtil.isReady()) {
        console.error('[StepReporter] crypto not ready, skip queue persist');
        return;
      }
      let text: string = '';
      try {
        text = EncryptUtil.encryptSync(plain);
      } catch (ee) {
        console.error('[StepReporter] encrypt queue failed, skip persist');
        return;
      }
      const ok: boolean = FileUtil.atomicWriteText(path, text);
      if (!ok) {
        try {
          FileUtil.writeText(`${path}.bak`, text);
        } catch (e) {
          // 忽略
        }
      }
    } catch (e) {
      // 忽略
    }
  }

  private fillIdentity(rec: Record<string, Object>): void {
    const dev: Object | undefined = rec['device_id'];
    if (typeof dev !== 'string' || (dev as string).length === 0) {
      rec['device_id'] = this.deviceId;
    }
    const sid: Object | undefined = rec['session_id'];
    if (typeof sid !== 'string' || (sid as string).length === 0) {
      rec['session_id'] = this.sessionId;
    }
    const dname: Object | undefined = rec['device_name'];
    if (typeof dname !== 'string' || (dname as string).length === 0) {
      rec['device_name'] = this.deviceName;
    }
  }

  private async doFlush(): Promise<void> {
    // 将内存缓冲并入本次待发快照（统一从 queue+buffer 取最旧的批次）
    // 注意：立即清空 buffer，等待网络返回期间 step() 新写入的记录只进入新 buffer，
    // 后续成功/失败分支不再清空 buffer，避免丢失等待期间产生的步骤。
    const combined: Record<string, Object>[] = this.queue.concat(this.buffer);
    this.buffer = [];
    if (combined.length === 0) {
      return;
    }
    const target: PresenceTarget = presenceTarget(true);
    if (!target.configured) {
      // 未配置桌面地址或未填写同步令牌：全部保留到离线队列等待配置（不刷 401/429）
      this.queue = combined;
      this.trimOverflow();
      this.rebuildHeldIds();
      this.persistQueue();
      return;
    }
    if (Date.now() < this.nextAllowedAt) {
      // 鉴权失败/限流冷却中：已取出的旧缓冲放回队列，新缓冲保留在内存，等待冷却结束
      this.queue = combined;
      this.rebuildHeldIds();
      return;
    }
    const batchSize: number = combined.length > STEP_MAX_BATCH ? STEP_MAX_BATCH : combined.length;
    const batch: Record<string, Object>[] = [];
    for (let i = 0; i < batchSize; i++) {
      const rec: Record<string, Object> = combined[i];
      this.fillIdentity(rec);
      batch.push(rec);
    }
    let bodyText: string = '';
    try {
      const body: Record<string, Object> = {};
      body['steps'] = batch;
      bodyText = JSON.stringify(body);
    } catch (e) {
      // 不可序列化批次：保留并等待下次
      this.queue = combined;
      this.trimOverflow();
      this.rebuildHeldIds();
      return;
    }
    const res: PresenceHttpResult = await presenceRequest('POST', `${target.base}/wenjian/steps`,
      target.headers, bodyText, STEP_TIMEOUT_MS);
    const success: boolean = res.ok && res.status >= 200 && res.status < 300;
    if (res.ok && (res.status === 401 || res.status === 403 || res.status === 429)) {
      // 鉴权失败/限流：固定 60 秒冷却，避免 10 秒重试累计触发服务端失败限流
      this.nextAllowedAt = Date.now() + 60000;
    }
    if (success) {
      this.nextAllowedAt = 0;
      const sentIds: Set<string> = new Set<string>();
      for (const r of batch) {
        const id: string = this.stepIdOf(r);
        if (id.length > 0) {
          sentIds.add(id);
        }
      }
      // 仅从队列中移除已发送项；等待期间新写入 buffer 的记录原样保留
      const remaining: Record<string, Object>[] = [];
      for (const r of this.queue) {
        if (!sentIds.has(this.stepIdOf(r))) {
          remaining.push(r);
        }
      }
      this.queue = remaining;
      this.trimOverflow();
      this.rebuildHeldIds();
      this.persistQueue();
      if (remaining.length > 0 || this.buffer.length > 0) {
        this.scheduleFlush(1000);
      }
      return;
    }
    // 失败：本次快照全部进入离线队列并持久化；等待期间新写入 buffer 的记录保留在内存
    this.queue = combined;
    this.trimOverflow();
    this.rebuildHeldIds();
    this.persistQueue();
  }
}

export const stepReporter: StepReporter = new StepReporter();

/** 构造单键 refs（ArkTS 禁止向 Record 参数直接传未类型化对象字面量） */
export function refs1(key: string, value: string): Record<string, string> {
  const r: Record<string, string> = {};
  r[key] = value;
  return r;
}

/** 构造双键 refs */
export function refs2(k1: string, v1: string, k2: string, v2: string): Record<string, string> {
  const r: Record<string, string> = {};
  r[k1] = v1;
  r[k2] = v2;
  return r;
}
