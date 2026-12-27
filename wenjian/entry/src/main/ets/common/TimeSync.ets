// 跨设备时间同步：GET /time（X-Sync-Token，4 秒超时，单飞），缓存最近偏移；
// 前台启动立即同步并每 5 分钟刷新一次；离线/失败 offset=0 并标记未同步。
// nowMs() = Date.now() + offset；采集 meta 写入 captured_at（用 TimeSync）与 time_offset_ms。
import { http } from '@kit.NetworkKit';
import { agentRepo } from '../agent/AgentRepository';
import { AgentConfig } from '../agent/AgentTypes';
import { syncAuthHeaders } from '../agent/SyncAuth';
import { TimeSyncCore } from './TimeSyncPure';

const SYNC_TIMEOUT_MS: number = 4000;
const SYNC_INTERVAL_MS: number = 5 * 60 * 1000;

export interface TimeSyncResult {
  ok: boolean;
  offsetMs: number;
  serverTimeMs: number;
  beijingTime: string;
  error: string;
}

function errText(e: Object): string {
  if (e instanceof Error) {
    const m: string = (e as Error).message;
    return m.length > 0 ? m : (e as Error).name;
  }
  try {
    return JSON.stringify(e);
  } catch (er) {
    return `${e}`;
  }
}

export class TimeSync {
  private core: TimeSyncCore = new TimeSyncCore();
  private inflight: Promise<TimeSyncResult> | null = null;
  private timer: number = -1;
  private started: boolean = false;
  private lastError: string = '';

  offsetMs(): number {
    return this.core.offsetMs();
  }

  isSynced(): boolean {
    return this.core.isSynced();
  }

  nowMs(): number {
    return this.core.nowMs(Date.now());
  }

  timeOffsetText(): string {
    return this.core.text();
  }

  isLargeOffset(): boolean {
    return this.core.isLargeOffset();
  }

  lastSyncError(): string {
    return this.lastError;
  }

  private applyUnknown(msg: string): TimeSyncResult {
    this.core.markUnknown();
    this.lastError = msg;
    return { ok: false, offsetMs: 0, serverTimeMs: 0, beijingTime: '', error: msg };
  }

  /** 单飞：并发调用复用同一个 Promise */
  async syncNow(): Promise<TimeSyncResult> {
    if (this.inflight !== null) {
      return this.inflight;
    }
    this.inflight = this.doSync();
    try {
      return await this.inflight;
    } finally {
      this.inflight = null;
    }
  }

  private async doSync(): Promise<TimeSyncResult> {
    const cfg: AgentConfig = agentRepo.getConfig();
    const base: string = cfg.baseUrl.trim().replace(/\/+$/, '');
    if (base.length === 0) {
      return this.applyUnknown('未配置犀照地址');
    }
    if (cfg.token.trim().length === 0) {
      // 令牌未配置：跳过 /time 请求，不发无令牌请求触发 401/429
      return this.applyUnknown('未配置桌面同步令牌：请在 设置→同步与令牌 填写 X-Sync-Token');
    }
    const req: http.HttpRequest = http.createHttp();
    const before: number = Date.now();
    try {
      const res: http.HttpResponse = await req.request(`${base}/time`, {
        method: http.RequestMethod.GET,
        header: syncAuthHeaders(cfg, false),
        connectTimeout: SYNC_TIMEOUT_MS,
        readTimeout: SYNC_TIMEOUT_MS,
        expectDataType: http.HttpDataType.STRING
      });
      const after: number = Date.now();
      const text: string = typeof res.result === 'string' ? res.result as string : '';
      if (res.responseCode !== 200) {
        return this.applyUnknown(`时间同步失败：HTTP ${res.responseCode}`);
      }
      let obj: Record<string, Object> | null = null;
      try {
        const parsed: Object = JSON.parse(text) as Object;
        if (typeof parsed === 'object' && parsed !== null && !Array.isArray(parsed)) {
          obj = parsed as Record<string, Object>;
        }
      } catch (pe) {
        obj = null;
      }
      if (obj === null) {
        return this.applyUnknown('时间同步失败：返回不是有效 JSON');
      }
      if (obj['ok'] === false) {
        const msg: string = typeof obj['message'] === 'string' ? obj['message'] as string : '服务端返回 ok=false';
        return this.applyUnknown(`时间同步失败：${msg}`);
      }
      const raw: Object | undefined = obj['server_time_ms'];
      let server: number = NaN;
      if (typeof raw === 'number') {
        server = raw as number;
      } else if (typeof raw === 'string') {
        server = Number(raw as string);
      }
      if (!Number.isFinite(server) || server <= 0) {
        return this.applyUnknown('时间同步失败：缺少 server_time_ms');
      }
      const offset: number = this.core.applyServerTime(server, before, after);
      this.lastError = '';
      const bj: string = typeof obj['beijing_time'] === 'string' ? obj['beijing_time'] as string : '';
      return { ok: true, offsetMs: offset, serverTimeMs: server, beijingTime: bj, error: '' };
    } catch (e) {
      return this.applyUnknown(`时间同步失败：${errText(e as Object)}`);
    } finally {
      try { req.destroy(); } catch (er) { /* ignore */ }
    }
  }

  /** 前台启动：立即同步一次并开启 5 分钟定时刷新（幂等） */
  start(): void {
    this.started = true;
    void this.syncNow();
    if (this.timer === -1) {
      this.timer = setInterval((): void => {
        if (this.started) {
          void this.syncNow();
        }
      }, SYNC_INTERVAL_MS);
    }
  }

  stop(): void {
    this.started = false;
    if (this.timer !== -1) {
      clearInterval(this.timer);
      this.timer = -1;
    }
  }
}

export const timeSync: TimeSync = new TimeSync();
