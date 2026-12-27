// 犀照语义意图客户端：主判定调用桌面 8766 POST /intent/resolve，能力目录 GET /capabilities 仅用于说明/缓存。
// 协议：POST /intent/resolve，body {text, source, context:{page, case_id}}；头 X-Sync-Token（复用 SyncAuth，无 Origin 头）。
// 超时：connectTimeout 4000ms，readTimeout 15000ms；HTTP 401 返回令牌配置提示；其他失败/超时返回 ok=false + error。
// 请求串行排队，单次请求在 finally 中 destroy；不记录用户 text 到 hilog。
import { http } from '@kit.NetworkKit';
import { agentRepo } from '../agent/AgentRepository';
import { AgentConfig } from '../agent/AgentTypes';
import { syncAuthHeaders } from '../agent/SyncAuth';

export type IntentSource = 'voice' | 'text';

export const INTENT_MAX_TEXT_CHARS: number = 2000;
export const INTENT_CONNECT_TIMEOUT_MS: number = 4000;
export const INTENT_READ_TIMEOUT_MS: number = 15000;
export const INTENT_MAX_COMMANDS: number = 5;
const CAP_CACHE_TTL_MS: number = 10 * 60 * 1000;
const CAP_CONNECT_TIMEOUT_MS: number = 4000;
const CAP_READ_TIMEOUT_MS: number = 8000;

export interface IntentRequestContext {
  page: string;
  caseId: string;
}

export interface IntentCommand {
  commandId: string;
  params: Record<string, Object>;
  risk: string;
  requiresConfirm: boolean;
  confidence: number;
  reason: string;
}

export interface IntentResult {
  ok: boolean;
  requestId: string;
  intent: string;
  commands: IntentCommand[];
  reply: string;
  confidence: number;
  mode: string;
  error: string;
  status: number;
  unauthorized: boolean;
}

export interface IntentCapability {
  id: string;
  title: string;
  description: string;
  group: string;
  scope: string;
  risk: string;
  requiresConfirm: boolean;
}

export interface CapabilitiesResult {
  ok: boolean;
  version: string;
  commands: IntentCapability[];
  error: string;
}

export interface IntentHttpResponse {
  status: number;
  body: string;
}

export interface IntentTransport {
  request(method: string, url: string, headers: Record<string, string>, body: string,
    connectTimeout: number, readTimeout: number): Promise<IntentHttpResponse>;
}

/** 当前页面上下文（由 Index 在切换 Tab 时写入，随 resolve 的 context.page 上行） */
export class IntentPageState {
  private page: string = '会议';

  setPage(page: string): void {
    const p: string = page.trim();
    if (p.length > 0) {
      this.page = p;
    }
  }

  getPage(): string {
    return this.page;
  }
}

export const intentPageState: IntentPageState = new IntentPageState();

function errorResult(error: string, status: number, unauthorized: boolean): IntentResult {
  return {
    ok: false, requestId: '', intent: '', commands: [], reply: '', confidence: 0,
    mode: '', error: error, status: status, unauthorized: unauthorized
  };
}

function asRecord(v: Object | undefined | null): Record<string, Object> | null {
  if (v === undefined || v === null) {
    return null;
  }
  if (typeof v !== 'object') {
    return null;
  }
  if (Array.isArray(v)) {
    return null;
  }
  return v as Record<string, Object>;
}

function readString(rec: Record<string, Object>, key: string): string {
  const v: Object = rec[key];
  if (v !== undefined && v !== null && typeof v === 'string') {
    return v as string;
  }
  return '';
}

function readBoolOrNull(rec: Record<string, Object>, key: string): boolean | null {
  const v: Object = rec[key];
  if (v !== undefined && v !== null && typeof v === 'boolean') {
    return v as boolean;
  }
  return null;
}

function readNumberOrNull(rec: Record<string, Object>, key: string): number | null {
  const v: Object = rec[key];
  if (v !== undefined && v !== null && typeof v === 'number') {
    const n: number = v as number;
    if (!isNaN(n) && isFinite(n)) {
      return n;
    }
  }
  return null;
}

function clamp01(n: number): number {
  if (isNaN(n) || n < 0) {
    return 0;
  }
  if (n > 1) {
    return 1;
  }
  return n;
}

function parseJsonRecord(text: string): Record<string, Object> | null {
  try {
    const parsed: Object = JSON.parse(text) as Object;
    return asRecord(parsed);
  } catch (e) {
    return null;
  }
}

function errText(e: Object): string {
  if (e instanceof Error) {
    return e.message.length > 0 ? e.message : e.name;
  }
  if (typeof e === 'string') {
    return e as string;
  }
  try {
    const s: string = JSON.stringify(e);
    return s !== undefined && s !== null && s.length > 0 ? s : '未知错误';
  } catch (err) {
    return '未知错误';
  }
}

function normalizeBase(raw: string): string {
  const t: string = raw.trim();
  let end: number = t.length;
  while (end > 0 && t.charAt(end - 1) === '/') {
    end--;
  }
  return t.substring(0, end);
}

interface ParsedParams {
  params: Record<string, Object>;
  valid: boolean;
}

/** 严格校验 params：必须是对象；仅保留 string/number/boolean 标量值，忽略未知/嵌套字段 */
function parseParams(raw: Object | undefined): ParsedParams {
  const out: Record<string, Object> = {};
  if (raw === undefined || raw === null) {
    return { params: out, valid: true };
  }
  const obj: Record<string, Object> | null = asRecord(raw);
  if (obj === null) {
    return { params: out, valid: false };
  }
  const keys: string[] = Object.keys(obj);
  for (let i: number = 0; i < keys.length; i++) {
    const k: string = keys[i];
    const v: Object = obj[k];
    if (v === undefined || v === null) {
      continue;
    }
    const tv: string = typeof v;
    if (tv === 'string' || tv === 'boolean') {
      out[k] = v;
    } else if (tv === 'number') {
      const n: number = v as number;
      if (!isNaN(n) && isFinite(n)) {
        out[k] = n;
      }
    }
    // 嵌套对象/数组等非标量参数直接丢弃
  }
  return { params: out, valid: true };
}

interface ParsedCommands {
  commands: IntentCommand[];
  invalid: number;
  structuralError: boolean;
}

function parseCommandsArray(raw: Object | undefined): ParsedCommands {
  const result: ParsedCommands = { commands: [], invalid: 0, structuralError: false };
  if (raw === undefined || raw === null) {
    return result;
  }
  if (!Array.isArray(raw)) {
    result.structuralError = true;
    return result;
  }
  const arr: Object[] = raw as Object[];
  const limit: number = arr.length > INTENT_MAX_COMMANDS ? INTENT_MAX_COMMANDS : arr.length;
  if (arr.length > INTENT_MAX_COMMANDS) {
    result.invalid += arr.length - INTENT_MAX_COMMANDS;
  }
  for (let i: number = 0; i < limit; i++) {
    const item: Record<string, Object> | null = asRecord(arr[i]);
    if (item === null) {
      result.invalid++;
      continue;
    }
    let cid: string = readString(item, 'commandId');
    if (cid.length === 0) {
      cid = readString(item, 'command_id');
    }
    if (cid.length === 0) {
      cid = readString(item, 'id');
    }
    if (cid.length === 0 || cid.length > 128) {
      result.invalid++;
      continue;
    }
    const rawParams: Object = item['params'];
    const parsedParams: ParsedParams = parseParams(rawParams);
    if (!parsedParams.valid) {
      result.invalid++;
      continue;
    }
    let risk: string = readString(item, 'risk');
    if (risk.length === 0) {
      risk = 'read';
    }
    const rc: boolean | null = readBoolOrNull(item, 'requiresConfirm');
    const requiresConfirm: boolean = rc === null ? false : rc;
    const confNum: number | null = readNumberOrNull(item, 'confidence');
    const confidence: number = confNum === null ? 0 : clamp01(confNum);
    const reason: string = readString(item, 'reason');
    const cmd: IntentCommand = {
      commandId: cid,
      params: parsedParams.params,
      risk: risk,
      requiresConfirm: requiresConfirm,
      confidence: confidence,
      reason: reason
    };
    result.commands.push(cmd);
  }
  return result;
}

/** 解析 /intent/resolve 响应（严格校验字段类型，避免强断言崩溃） */
export function parseIntentResponse(status: number, body: string): IntentResult {
  if (status === 401) {
    return errorResult('桌面犀照同步令牌校验失败（HTTP 401）：请在 设置 → 同步与令牌 填写正确的 X-Sync-Token。', 401, true);
  }
  const rec: Record<string, Object> | null = parseJsonRecord(body);
  if (rec === null) {
    if (status !== 200) {
      return errorResult(`语义服务返回错误（HTTP ${status}）`, status, false);
    }
    return errorResult('语义服务返回了无法解析的 JSON', status, false);
  }
  const okVal: Object = rec['ok'];
  if (okVal !== true) {
    let msg: string = readString(rec, 'message');
    if (msg.length === 0) {
      msg = readString(rec, 'error');
    }
    if (msg.length === 0) {
      msg = status !== 200 ? `HTTP ${status}` : '语义服务返回失败';
    }
    if (status === 200) {
      return errorResult(`语义服务返回失败：${msg}`, status, false);
    }
    return errorResult(`语义服务返回错误（HTTP ${status}）：${msg}`, status, false);
  }
  if (status !== 200) {
    return errorResult(`语义服务返回异常状态（HTTP ${status}）`, status, false);
  }
  const rawIntent: string = readString(rec, 'intent');
  const parsed: ParsedCommands = parseCommandsArray(rec['commands']);
  if (parsed.structuralError) {
    return errorResult('语义服务返回的命令字段格式无效（commands 必须为数组）', status, false);
  }
  if (parsed.invalid > 0 && parsed.commands.length === 0) {
    return errorResult('语义服务返回的命令格式无效', status, false);
  }
  let intent: string = 'chat';
  let commands: IntentCommand[] = [];
  if (rawIntent === 'command' || rawIntent === 'sequence') {
    if (parsed.commands.length > 0) {
      intent = parsed.commands.length > 1 ? 'sequence' : 'command';
      commands = parsed.commands;
    } else {
      intent = 'chat';
      commands = [];
    }
  } else if (rawIntent === 'chat' || rawIntent === 'query' || rawIntent.length === 0) {
    intent = 'chat';
    commands = [];
  } else {
    // 未知 intent 值：保守按 chat 处理，不执行任何命令
    intent = 'chat';
    commands = [];
  }
  const modeRaw: string = readString(rec, 'mode');
  const mode: string = modeRaw === 'fallback' ? 'fallback' : 'llm';
  const confNum: number | null = readNumberOrNull(rec, 'confidence');
  const confidence: number = confNum === null ? 0 : clamp01(confNum);
  return {
    ok: true,
    requestId: readString(rec, 'request_id'),
    intent: intent,
    commands: commands,
    reply: readString(rec, 'reply'),
    confidence: confidence,
    mode: mode,
    error: readString(rec, 'error'),
    status: status,
    unauthorized: false
  };
}

/** 解析 /capabilities 响应 */
export function parseCapabilitiesResponse(status: number, body: string): CapabilitiesResult {
  if (status === 401) {
    return { ok: false, version: '', commands: [], error: '桌面犀照同步令牌校验失败（HTTP 401）：请在 设置 → 同步与令牌 填写正确的 X-Sync-Token。' };
  }
  const rec: Record<string, Object> | null = parseJsonRecord(body);
  if (rec === null) {
    return { ok: false, version: '', commands: [], error: status === 200 ? '能力目录不是合法 JSON' : `HTTP ${status}` };
  }
  if (rec['ok'] !== true) {
    let msg: string = readString(rec, 'message');
    if (msg.length === 0) {
      msg = readString(rec, 'error');
    }
    return { ok: false, version: '', commands: [], error: msg.length > 0 ? msg : `HTTP ${status}` };
  }
  const raw: Object = rec['commands'];
  if (!Array.isArray(raw)) {
    return { ok: false, version: '', commands: [], error: '能力目录格式无效（commands 必须为数组）' };
  }
  const arr: Object[] = raw as Object[];
  const commands: IntentCapability[] = [];
  for (let i: number = 0; i < arr.length; i++) {
    const item: Record<string, Object> | null = asRecord(arr[i]);
    if (item === null) {
      continue;
    }
    const id: string = readString(item, 'id');
    if (id.length === 0) {
      continue;
    }
    const rc: boolean | null = readBoolOrNull(item, 'requiresConfirm');
    commands.push({
      id: id,
      title: readString(item, 'title'),
      description: readString(item, 'description'),
      group: readString(item, 'group'),
      scope: readString(item, 'scope'),
      risk: readString(item, 'risk'),
      requiresConfirm: rc === null ? false : rc
    });
  }
  return { ok: true, version: readString(rec, 'version'), commands: commands, error: '' };
}

class DefaultHttpTransport implements IntentTransport {
  async request(method: string, url: string, headers: Record<string, string>, body: string,
    connectTimeout: number, readTimeout: number): Promise<IntentHttpResponse> {
    const req: http.HttpRequest = http.createHttp();
    try {
      const options: http.HttpRequestOptions = {
        method: method === 'POST' ? http.RequestMethod.POST : http.RequestMethod.GET,
        header: headers,
        expectDataType: http.HttpDataType.STRING,
        connectTimeout: connectTimeout,
        readTimeout: readTimeout
      };
      if (method === 'POST') {
        options.extraData = body;
      }
      const res: http.HttpResponse = await req.request(url, options);
      const raw: Object = res.result;
      const text: string = typeof raw === 'string' ? raw as string : '';
      return { status: res.responseCode, body: text };
    } finally {
      req.destroy();
    }
  }
}

export class IntentClient {
  private transportOverride: IntentTransport | null = null;
  private defaultTransport: IntentTransport = new DefaultHttpTransport();
  private resolveTail: Promise<void> = Promise.resolve();
  private capTail: Promise<void> = Promise.resolve();
  private capCache: CapabilitiesResult | null = null;
  private capCacheKey: string = '';
  private capCacheAt: number = 0;

  /** 测试/特殊环境注入传输实现；传 null 恢复默认 http 实现 */
  setTransport(transport: IntentTransport | null): void {
    this.transportOverride = transport;
  }

  private transport(): IntentTransport {
    return this.transportOverride !== null ? this.transportOverride : this.defaultTransport;
  }

  private async sendWithTimeout(method: string, url: string, headers: Record<string, string>, body: string,
    connectTimeout: number, readTimeout: number): Promise<IntentHttpResponse> {
    const transport: IntentTransport = this.transport();
    const timeoutMs: number = connectTimeout + readTimeout + 500;
    let timer: number = -1;
    const timeoutTask: Promise<IntentHttpResponse> = new Promise<IntentHttpResponse>(
      (resolve: (v: IntentHttpResponse) => void, reject: (e: Object) => void): void => {
        timer = setTimeout((): void => {
          reject(new Error('INTENT_TIMEOUT'));
        }, timeoutMs);
      });
    const requestTask: Promise<IntentHttpResponse> = transport.request(method, url, headers, body, connectTimeout, readTimeout);
    try {
      const res: IntentHttpResponse = await Promise.race<IntentHttpResponse>([requestTask, timeoutTask]);
      return res;
    } finally {
      if (timer >= 0) {
        clearTimeout(timer);
      }
    }
  }

  private enqueueResolve(task: () => Promise<IntentResult>): Promise<IntentResult> {
    const run: Promise<IntentResult> = this.resolveTail.then((): Promise<IntentResult> => task());
    this.resolveTail = run.then((): void => {}, (): void => {});
    return run;
  }

  private enqueueCapabilities(task: () => Promise<CapabilitiesResult>): Promise<CapabilitiesResult> {
    const run: Promise<CapabilitiesResult> = this.capTail.then((): Promise<CapabilitiesResult> => task());
    this.capTail = run.then((): void => {}, (): void => {});
    return run;
  }

  /** 主判定：POST /intent/resolve；任何失败返回 ok=false + error，不抛出 */
  async resolve(text: string, source: IntentSource, ctx: IntentRequestContext): Promise<IntentResult> {
    return this.enqueueResolve((): Promise<IntentResult> => this.doResolve(text, source, ctx));
  }

  private async doResolve(text: string, source: IntentSource, ctx: IntentRequestContext): Promise<IntentResult> {
    const trimmed: string = text.trim();
    if (trimmed.length === 0) {
      return errorResult('输入为空', 0, false);
    }
    if (trimmed.length > INTENT_MAX_TEXT_CHARS) {
      return errorResult(`输入过长（最多 ${INTENT_MAX_TEXT_CHARS} 字符），请精简后再试`, 0, false);
    }
    const cfg: AgentConfig = agentRepo.getConfig();
    const base: string = normalizeBase(cfg.baseUrl);
    if (base.length === 0) {
      return errorResult('未配置桌面犀照地址：请在 设置 → 同步与令牌 填写桌面地址', 0, false);
    }
    if (cfg.token.trim().length === 0) {
      return errorResult('未配置桌面同步令牌：请在 设置 → 同步与令牌 填写犀照桌面端的 X-Sync-Token', 0, false);
    }
    const lower: string = base.toLowerCase();
    if (!lower.startsWith('http://') && !lower.startsWith('https://')) {
      return errorResult('桌面犀照地址必须以 http:// 或 https:// 开头', 0, false);
    }
    const headers: Record<string, string> = syncAuthHeaders(cfg, true);
    // 不添加 Origin 头；body 仅含 text/source/context
    const page: string = ctx.page.length > 64 ? ctx.page.substring(0, 64) : ctx.page;
    const caseId: string = ctx.caseId.length > 128 ? ctx.caseId.substring(0, 128) : ctx.caseId;
    const contextObj: Record<string, Object> = {};
    contextObj['page'] = page;
    contextObj['case_id'] = caseId;
    const reqBody: Record<string, Object> = {};
    reqBody['text'] = trimmed;
    reqBody['source'] = source;
    reqBody['context'] = contextObj;
    const bodyText: string = JSON.stringify(reqBody);
    try {
      const res: IntentHttpResponse = await this.sendWithTimeout('POST', `${base}/intent/resolve`, headers,
        bodyText, INTENT_CONNECT_TIMEOUT_MS, INTENT_READ_TIMEOUT_MS);
      return parseIntentResponse(res.status, res.body);
    } catch (e) {
      const msg: string = errText(e as Object);
      if (msg.indexOf('INTENT_TIMEOUT') >= 0) {
        return errorResult('语义解析请求超时（桌面犀照未在限定时间内响应）', 0, false);
      }
      return errorResult(`未连接犀照语义服务：${msg}`, 0, false);
    }
  }

  /** GET /capabilities：能力目录（仅 UI/说明用途；默认缓存，force=true 强制刷新） */
  async fetchCapabilities(force: boolean = false): Promise<CapabilitiesResult> {
    return this.enqueueCapabilities((): Promise<CapabilitiesResult> => this.doFetchCapabilities(force));
  }

  private cloneCapabilities(r: CapabilitiesResult): CapabilitiesResult {
    return { ok: r.ok, version: r.version, commands: r.commands.slice(), error: r.error };
  }

  getCachedCapabilities(): IntentCapability[] {
    return this.capCache !== null ? this.capCache.commands.slice() : [];
  }

  invalidateCapabilities(): void {
    this.capCache = null;
    this.capCacheKey = '';
    this.capCacheAt = 0;
  }

  private async doFetchCapabilities(force: boolean): Promise<CapabilitiesResult> {
    const cfg: AgentConfig = agentRepo.getConfig();
    const base: string = normalizeBase(cfg.baseUrl);
    const key: string = `${base}|${cfg.token.trim()}`;
    if (!force && this.capCache !== null && this.capCacheKey === key &&
      Date.now() - this.capCacheAt < CAP_CACHE_TTL_MS) {
      return this.cloneCapabilities(this.capCache);
    }
    if (base.length === 0) {
      return { ok: false, version: '', commands: [], error: '未配置桌面犀照地址' };
    }
    if (cfg.token.trim().length === 0) {
      return { ok: false, version: '', commands: [], error: '未配置桌面同步令牌：请在 设置 → 同步与令牌 填写 X-Sync-Token' };
    }
    const lower: string = base.toLowerCase();
    if (!lower.startsWith('http://') && !lower.startsWith('https://')) {
      return { ok: false, version: '', commands: [], error: '桌面犀照地址必须以 http:// 或 https:// 开头' };
    }
    const headers: Record<string, string> = syncAuthHeaders(cfg, false);
    try {
      const res: IntentHttpResponse = await this.sendWithTimeout('GET', `${base}/capabilities`, headers,
        '', CAP_CONNECT_TIMEOUT_MS, CAP_READ_TIMEOUT_MS);
      const parsed: CapabilitiesResult = parseCapabilitiesResponse(res.status, res.body);
      if (parsed.ok) {
        this.capCache = parsed;
        this.capCacheKey = key;
        this.capCacheAt = Date.now();
      }
      return this.cloneCapabilities(parsed);
    } catch (e) {
      const msg: string = errText(e as Object);
      if (msg.indexOf('INTENT_TIMEOUT') >= 0) {
        return { ok: false, version: '', commands: [], error: '能力目录请求超时' };
      }
      return { ok: false, version: '', commands: [], error: `未连接犀照语义服务：${msg}` };
    }
  }
}

export const intentClient: IntentClient = new IntentClient();
