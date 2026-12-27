// 向桌面犀照上报当前态势（POST /presence/update）：
// - device_id 持久化（preferences 随机 UUID，仅生成一次）；device_name 取设备型号；
// - 页面/活动变化立即上报（500ms 防抖），前台每 10 秒心跳一次，后台停止；
// - 请求超时 4 秒，单飞（发送期间新变化只保留最新快照），失败静默指数退避，不阻塞 UI；
// - 令牌复用 syncAuthHeaders（无 Origin 头），地址复用 agentRepo.baseUrl；
// - 仅上报摘要（活动/计数/证据编号），敏感文本在 PresenceLogic.sanitizeDetail 中剔除。
import { http } from '@kit.NetworkKit';
import { preferences } from '@kit.ArkData';
import { deviceInfo } from '@kit.BasicServicesKit';
import { util } from '@kit.ArkTS';
import { agentRepo } from '../agent/AgentRepository';
import { AgentConfig } from '../agent/AgentTypes';
import { syncAuthHeaders } from '../agent/SyncAuth';
import { eventBus, Topics } from './EventBus';
import {
  buildPresencePayload,
  normalizePresenceActivity,
  normalizePresencePage,
  PresenceInput
} from './PresenceLogic';

export const PRESENCE_STORE_NAME: string = 'yixiang_presence';
export const PRESENCE_KEY_DEVICE_ID: string = 'presence_device_id';
export const PRESENCE_DEBOUNCE_MS: number = 500;
export const PRESENCE_HEARTBEAT_MS: number = 10000;
export const PRESENCE_TIMEOUT_MS: number = 4000;
const BACKOFF_BASE_MS: number = 2000;
const BACKOFF_MAX_MS: number = 60000;

export interface PresenceHttpResult {
  ok: boolean;
  status: number;
  body: string;
  error: string;
}

export interface PresenceTarget {
  base: string;
  configured: boolean;
  /** 是否已填写 X-Sync-Token；未填写时正常请求一律跳过 */
  hasToken: boolean;
  headers: Record<string, string>;
}

export function normalizePresenceBase(raw: string): string {
  const t: string = (raw ?? '').trim();
  let end: number = t.length;
  while (end > 0 && t.charAt(end - 1) === '/') {
    end--;
  }
  const base: string = t.substring(0, end);
  const lower: string = base.toLowerCase();
  if (!lower.startsWith('http://') && !lower.startsWith('https://')) {
    return '';
  }
  return base;
}

/** 读取犀照地址与鉴权头（无 Origin 头）；未配置地址或未填令牌均返回 configured=false */
export function presenceTarget(json: boolean): PresenceTarget {
  const cfg: AgentConfig = agentRepo.getConfig();
  const base: string = normalizePresenceBase(cfg.baseUrl);
  const hasToken: boolean = cfg.token.trim().length > 0;
  return {
    base: base,
    // 未配置令牌时不发请求：避免后台心跳/步骤/推送轮询反复 401 并触发失败限流
    configured: base.length > 0 && hasToken,
    hasToken: hasToken,
    headers: syncAuthHeaders(cfg, json)
  };
}

/** 统一 JSON 请求（4 秒超时，任何异常返回 ok=false 不抛出） */
export async function presenceRequest(method: string, url: string, headers: Record<string, string>,
  body: string, timeoutMs: number): Promise<PresenceHttpResult> {
  const req: http.HttpRequest = http.createHttp();
  try {
    const options: http.HttpRequestOptions = {
      method: method === 'POST' ? http.RequestMethod.POST : http.RequestMethod.GET,
      header: headers,
      expectDataType: http.HttpDataType.STRING,
      connectTimeout: timeoutMs,
      readTimeout: timeoutMs
    };
    if (method === 'POST') {
      options.extraData = body;
    }
    const res: http.HttpResponse = await req.request(url, options);
    const raw: Object = res.result;
    const text: string = typeof raw === 'string' ? raw as string : '';
    return { ok: true, status: res.responseCode, body: text, error: '' };
  } catch (e) {
    let msg: string = '网络请求失败';
    if (e instanceof Error) {
      msg = e.message.length > 0 ? e.message : e.name;
    }
    return { ok: false, status: 0, body: '', error: msg };
  } finally {
    try { req.destroy(); } catch (err) { /* ignore */ }
  }
}

function randomId(prefix: string): string {
  try {
    return `${prefix}_${util.generateRandomUUID(true)}`;
  } catch (e) {
    const r1: string = Math.random().toString(36).substring(2, 10);
    const r2: string = Math.random().toString(36).substring(2, 10);
    return `${prefix}_${Date.now().toString(36)}_${r1}${r2}`;
  }
}

export class PresenceReporter {
  private store: preferences.Preferences | null = null;
  private initializing: Promise<void> | null = null;
  private initialized: boolean = false;
  private deviceId: string = '';
  private deviceName: string = 'HarmonyOS 设备';
  private sessionId: string = '';
  private page: string = 'meeting';
  private activity: string = 'idle';
  private caseId: string = '';
  private caseTitle: string = '';
  private meetingId: string = '';
  private evidenceRef: string = '';
  private detail: Record<string, Object> = {};
  private foreground: boolean = true;
  private heartbeatTimer: number = -1;
  private debounceTimer: number = -1;
  private sending: boolean = false;
  private pending: boolean = false;
  private failures: number = 0;
  private nextAllowedAt: number = 0;

  /** 幂等初始化：加载/生成持久 device_id、设备名、会话 ID */
  async ensureInit(context: Context): Promise<void> {
    if (this.initialized) {
      return;
    }
    if (this.initializing !== null) {
      await this.initializing;
      return;
    }
    this.initializing = this.doInit(context);
    try {
      await this.initializing;
    } finally {
      this.initializing = null;
    }
  }

  private async doInit(context: Context): Promise<void> {
    this.deviceName = this.readDeviceName();
    this.sessionId = randomId('s');
    let id: string = '';
    try {
      const store: preferences.Preferences = await preferences.getPreferences(context, PRESENCE_STORE_NAME);
      this.store = store;
      const saved: string = await store.get(PRESENCE_KEY_DEVICE_ID, '') as string;
      if (typeof saved === 'string' && saved.trim().length > 0) {
        id = saved.trim();
      } else {
        id = randomId('d');
        await store.put(PRESENCE_KEY_DEVICE_ID, id);
        await store.flush();
      }
    } catch (e) {
      id = id.length > 0 ? id : randomId('d');
    }
    this.deviceId = id;
    this.initialized = true;
    if (this.foreground) {
      this.ensureHeartbeat();
      this.scheduleReport();
    }
  }

  /** 兼容入口：与 ensureInit 相同 */
  async init(context: Context): Promise<void> {
    await this.ensureInit(context);
  }

  private readDeviceName(): string {
    try {
      const m: string = deviceInfo.marketName !== undefined && deviceInfo.marketName.length > 0
        ? deviceInfo.marketName : deviceInfo.productModel;
      const brand: string = deviceInfo.brand !== undefined && deviceInfo.brand.length > 0
        ? `${deviceInfo.brand} ` : '';
      const full: string = `${brand}${m}`.trim();
      return full.length > 0 ? full : 'HarmonyOS 设备';
    } catch (e) {
      return 'HarmonyOS 设备';
    }
  }

  getDeviceId(): string {
    return this.deviceId;
  }

  getDeviceName(): string {
    return this.deviceName;
  }

  getSessionId(): string {
    return this.sessionId;
  }

  getPage(): string {
    return this.page;
  }

  getActivity(): string {
    return this.activity;
  }

  isForeground(): boolean {
    return this.foreground;
  }

  setPage(page: string): void {
    const next: string = normalizePresencePage(page);
    if (next === this.page) {
      return;
    }
    this.page = next;
    this.scheduleReport();
  }

  setActivity(activity: string): void {
    const next: string = normalizePresenceActivity(activity);
    const changed: boolean = next !== this.activity;
    this.activity = next;
    eventBus.emit(Topics.PRESENCE_ACTIVITY, { activity: next, page: this.page });
    if (changed) {
      this.scheduleReport();
    }
  }

  setCase(caseId: string, caseTitle: string): void {
    const id: string = (caseId ?? '').trim();
    const title: string = (caseTitle ?? '').trim();
    if (id === this.caseId && title === this.caseTitle) {
      return;
    }
    this.caseId = id;
    this.caseTitle = title;
    this.scheduleReport();
  }

  setMeetingId(meetingId: string): void {
    const id: string = (meetingId ?? '').trim();
    if (id === this.meetingId) {
      return;
    }
    this.meetingId = id;
    this.scheduleReport();
  }

  setEvidenceRef(evidenceRef: string): void {
    const ref: string = (evidenceRef ?? '').trim();
    if (ref === this.evidenceRef) {
      return;
    }
    this.evidenceRef = ref;
    this.scheduleReport();
  }

  /** 仅保存可公开摘要（计数/工具/阶段等）；敏感字段在 buildPresencePayload 中剔除 */
  setDetail(detail: Record<string, Object>): void {
    this.detail = detail;
    this.scheduleReport();
  }

  /** 摘要：当前采集工具名（photo/measure/...） */
  setDetailTool(tool: string): void {
    const d: Record<string, Object> = {};
    const t: string = (tool ?? '').trim();
    if (t.length > 0) {
      d['tool'] = t;
    }
    this.detail = d;
    this.scheduleReport();
  }

  /** 摘要：协同扫描参与人数/片段数/分片标签 */
  setDetailCoop(participants: number, fragments: number, slice: string): void {
    const d: Record<string, Object> = {};
    d['participants'] = participants;
    d['fragments'] = fragments;
    const s: string = (slice ?? '').trim();
    if (s.length > 0) {
      d['slice'] = s;
    }
    this.detail = d;
    this.scheduleReport();
  }

  /** 前台启动：每 10 秒心跳上报（幂等） */
  start(): void {
    const was: boolean = this.foreground;
    this.foreground = true;
    this.ensureHeartbeat();
    eventBus.emit(Topics.PRESENCE_FOREGROUND, { foreground: true });
    if (!was || this.initialized) {
      this.scheduleReport();
      this.flush();
    }
  }

  /** 后台停止：清理心跳与防抖定时器，不再上报 */
  stop(): void {
    this.foreground = false;
    if (this.heartbeatTimer !== -1) {
      clearInterval(this.heartbeatTimer);
      this.heartbeatTimer = -1;
    }
    if (this.debounceTimer !== -1) {
      clearTimeout(this.debounceTimer);
      this.debounceTimer = -1;
    }
    eventBus.emit(Topics.PRESENCE_FOREGROUND, { foreground: false });
  }

  private ensureHeartbeat(): void {
    if (this.heartbeatTimer !== -1) {
      return;
    }
    this.heartbeatTimer = setInterval((): void => {
      if (!this.foreground) {
        return;
      }
      this.flush();
    }, PRESENCE_HEARTBEAT_MS);
  }

  private scheduleReport(): void {
    if (!this.foreground || !this.initialized) {
      return;
    }
    if (this.debounceTimer !== -1) {
      clearTimeout(this.debounceTimer);
    }
    this.debounceTimer = setTimeout((): void => {
      this.debounceTimer = -1;
      this.flush();
    }, PRESENCE_DEBOUNCE_MS);
  }

  /** 供测试/调试立即触发一次上报（仍受前台/未配置/退避约束） */
  async reportNow(): Promise<void> {
    if (this.debounceTimer !== -1) {
      clearTimeout(this.debounceTimer);
      this.debounceTimer = -1;
    }
    await this.flush();
  }

  private async flush(): Promise<void> {
    if (!this.initialized || !this.foreground || this.sending) {
      if (this.sending) {
        this.pending = true;
      }
      return;
    }
    const now: number = Date.now();
    if (now < this.nextAllowedAt) {
      return;
    }
    const target: PresenceTarget = presenceTarget(true);
    if (!target.configured) {
      return;
    }
    const input: PresenceInput = {
      deviceId: this.deviceId,
      deviceName: this.deviceName,
      page: this.page,
      activity: this.activity,
      caseId: this.caseId,
      caseTitle: this.caseTitle,
      meetingId: this.meetingId,
      evidenceRef: this.evidenceRef,
      detail: this.detail,
      sessionId: this.sessionId
    };
    let bodyText: string = '';
    try {
      bodyText = JSON.stringify(buildPresencePayload(input, now));
    } catch (e) {
      return;
    }
    this.sending = true;
    const res: PresenceHttpResult = await presenceRequest('POST', `${target.base}/presence/update`,
      target.headers, bodyText, PRESENCE_TIMEOUT_MS);
    this.sending = false;
    if (res.ok && res.status === 200) {
      this.failures = 0;
      this.nextAllowedAt = 0;
      if (this.pending) {
        this.pending = false;
        this.flush();
      }
      return;
    }
    if (res.ok && (res.status === 401 || res.status === 403 || res.status === 429)) {
      // 鉴权失败/限流：固定 60 秒冷却，避免 10 秒心跳在 60 秒窗口内累计 5 次失败触发服务端失败限流
      this.failures = Math.min(this.failures + 1, 8);
      this.nextAllowedAt = Date.now() + 60000;
      this.pending = false;
      return;
    }
    // 静默退避：不弹错、不阻塞 UI
    this.failures = Math.min(this.failures + 1, 8);
    const baseDelay: number = BACKOFF_BASE_MS * Math.pow(2, Math.min(this.failures - 1, 4));
    this.nextAllowedAt = Date.now() + Math.min(BACKOFF_MAX_MS, baseDelay);
    this.pending = false;
  }
}

export const presenceReporter: PresenceReporter = new PresenceReporter();
