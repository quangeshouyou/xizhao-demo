// 同步与冲突中心（闻简端）：
// 1) 同步健康 / 队列状态：GET {犀照base}/system/health（带 X-Sync-Token），真实展示
//    database / audit_chain / agent_queue / ingest_queue 等检查项与 detail；
// 2) 跨端同步冲突：POST {base}/sync/conflicts（source=all, limit=50，可按 case_id 过滤），
//    展示 counts（待处理/已解决、按严重度）、每条冲突的标题/来源/表/记录/kind/严重度/状态/
//    摘要/本地值 vs 远端值（长文本可展开）/案件；
// 3) 冲突解决（人工合并，写操作留痕审计）：POST {base}/sync/resolve，
//    resolution = local | remote | merged（可选填写合并值）| ignore，actor=wenjian；
//    提交前二次确认，请求中禁用防重入，成功展示后端真实 message 并刷新列表。
// 未配置犀照地址 / 未配置令牌 / 服务器不可达时如实显示真实错误，绝不伪造数据。
// 页面由 Index 以全屏浮层方式打开（与 SignTalkPage 相同）：{ onClose } 回调返回上一页。
import { common } from '@kit.AbilityKit';
import { http } from '@kit.NetworkKit';
import { promptAction } from '@kit.ArkUI';
import { Theme } from '../theme/Theme';
import { agentRepo } from '../agent/AgentRepository';
import {
  AGENT_TOKEN_REQUIRED_MESSAGE,
  AgentConfig,
  AgentError,
  agentBackendMessage,
  agentErrorMessage,
  agentGetString,
  agentHttpMessage
} from '../agent/AgentTypes';

const MAX_CONFLICTS: number = 50;
const MAX_VALUE_CHARS: number = 12000;
const HEALTH_POLL_MS: number = 30000;

/** GET /system/health 的单条检查 */
interface HealthCheckItem {
  name: string;
  status: string;
  detail: string;
}

interface ParsedHealth {
  checks: HealthCheckItem[];
  overall: string;
  summaryText: string;
}

/** POST /sync/conflicts 返回的一条冲突（解析后的展示结构） */
interface SyncConflict {
  id: string;
  source: string;
  table: string;
  recordRef: string;
  caseId: string;
  kind: string;
  title: string;
  summary: string;
  local: string;
  remote: string;
  severity: string;
  status: string;
  evidenceCount: number;
}

interface ParsedConflicts {
  conflicts: SyncConflict[];
  total: number;
  countOpen: number;
  countResolved: number;
  sevHigh: number;
  sevMedium: number;
  sevLow: number;
  bySourceText: string;
  summary: string;
  warnings: string[];
  requiresHumanReview: boolean;
}

interface HttpOutcome {
  ok: boolean;
  code: number;
  text: string;
  error: string;
}

function trimSlash(url: string): string {
  let end: number = url.length;
  while (end > 0 && url.charAt(end - 1) === '/') {
    end--;
  }
  return url.substring(0, end);
}

function pad2(n: number): string {
  return n < 10 ? `0${n}` : `${n}`;
}

function formatTs(ts: number): string {
  if (ts <= 0) {
    return '—';
  }
  const d: Date = new Date(ts);
  return `${d.getFullYear()}-${pad2(d.getMonth() + 1)}-${pad2(d.getDate())} ${pad2(d.getHours())}:${pad2(d.getMinutes())}:${pad2(d.getSeconds())}`;
}

function readNum(rec: Record<string, Object>, keys: string[], fallback: number): number {
  for (let i: number = 0; i < keys.length; i++) {
    const v: Object = rec[keys[i]];
    if (v === undefined || v === null) {
      continue;
    }
    if (typeof v === 'number') {
      return v as number;
    }
    if (typeof v === 'string') {
      const n: number = Number((v as string).trim());
      if (!isNaN(n)) {
        return n;
      }
    }
  }
  return fallback;
}

function readBool(rec: Record<string, Object>, keys: string[]): boolean {
  for (let i: number = 0; i < keys.length; i++) {
    const v: Object = rec[keys[i]];
    if (v === true || v === false) {
      return v as boolean;
    }
    if (typeof v === 'string') {
      const s: string = (v as string).trim().toLowerCase();
      if (s === 'true' || s === '1') {
        return true;
      }
      if (s === 'false' || s === '0') {
        return false;
      }
    }
  }
  return false;
}

/** 任意 JSON 值 → 可读文本（对象/数组转 JSON；超长截断并标注） */
function valueToText(v: Object, maxLen: number): string {
  if (v === undefined || v === null) {
    return '';
  }
  let s: string = '';
  if (typeof v === 'string') {
    s = (v as string).trim();
  } else if (typeof v === 'number' || typeof v === 'boolean') {
    s = String(v);
  } else {
    try {
      const j: string = JSON.stringify(v);
      s = j !== undefined && j !== null ? j : '';
    } catch (e) {
      s = '';
    }
  }
  if (s.length > maxLen) {
    return `${s.substring(0, maxLen)}…（内容过长已截断）`;
  }
  return s;
}

/** 把 {key: count} 统计对象转为 "key N · key N" 文本（不依赖索引签名） */
function mapSummaryText(v: Object): string {
  if (v === undefined || v === null || typeof v !== 'object' || Array.isArray(v)) {
    return '';
  }
  const rec: Record<string, Object> = v as Record<string, Object>;
  const keys: string[] = Object.keys(rec);
  const parts: string[] = [];
  for (let i: number = 0; i < keys.length; i++) {
    const k: string = keys[i];
    const vv: Object = rec[k];
    if (typeof vv === 'number') {
      parts.push(`${k} ${vv as number}`);
    } else if (typeof vv === 'string') {
      const s: string = (vv as string).trim();
      if (s.length > 0) {
        parts.push(`${k} ${s}`);
      }
    } else if (typeof vv === 'boolean') {
      parts.push(`${k} ${(vv as boolean) ? 'true' : 'false'}`);
    } else {
      parts.push(k);
    }
  }
  return parts.join(' · ');
}

function severityRankText(v: Object, key: string): number {
  if (v === undefined || v === null || typeof v !== 'object' || Array.isArray(v)) {
    return -1;
  }
  const rec: Record<string, Object> = v as Record<string, Object>;
  return readNum(rec, [key], -1);
}

/** 解析 GET /system/health 响应 */
function parseHealth(text: string): ParsedHealth {
  let obj: Record<string, Object>;
  try {
    obj = JSON.parse(text) as Record<string, Object>;
  } catch (e) {
    throw new AgentError('SYNC_BAD_RESPONSE', '健康检查接口返回了无法解析的 JSON');
  }
  if (obj === null || typeof obj !== 'object') {
    throw new AgentError('SYNC_BAD_RESPONSE', '健康检查接口返回格式异常');
  }
  const checks: HealthCheckItem[] = [];
  const rawChecks: Object = obj['checks'];
  if (Array.isArray(rawChecks)) {
    const arr: Object[] = rawChecks as Object[];
    for (let i: number = 0; i < arr.length; i++) {
      const item: Object = arr[i];
      if (typeof item !== 'object' || item === null) {
        continue;
      }
      const rec: Record<string, Object> = item as Record<string, Object>;
      const name: string = agentGetString(rec, 'name');
      if (name.length === 0) {
        continue;
      }
      checks.push({
        name: name,
        status: agentGetString(rec, 'status'),
        detail: valueToText(rec['detail'], 600)
      });
    }
  }
  if (checks.length === 0 && obj['ok'] === false) {
    const m: string = agentBackendMessage(text);
    throw new AgentError('SYNC_HEALTH_REJECTED', m.length > 0 ? m : '健康检查接口返回失败');
  }
  let overall: string = agentGetString(obj, 'overall');
  let summaryText: string = '';
  const summaryObj: Object = obj['summary'];
  if (typeof summaryObj === 'object' && summaryObj !== null && !Array.isArray(summaryObj)) {
    const sr: Record<string, Object> = summaryObj as Record<string, Object>;
    if (overall.length === 0) {
      overall = agentGetString(sr, 'overall');
    }
    summaryText = agentGetString(sr, 'message');
  }
  let nOk: number = 0;
  let nWarn: number = 0;
  let nFail: number = 0;
  for (let i: number = 0; i < checks.length; i++) {
    const st: string = checks[i].status.trim().toLowerCase();
    if (st === 'ok') {
      nOk++;
    } else if (st === 'fail') {
      nFail++;
    } else {
      nWarn++;
    }
  }
  if (overall.length === 0 && checks.length > 0) {
    overall = nFail > 0 ? 'fail' : (nWarn > 0 ? 'warn' : 'ok');
  }
  if (summaryText.length === 0 && checks.length > 0) {
    summaryText = `检查 ${checks.length} 项：正常 ${nOk} · 警告 ${nWarn} · 异常 ${nFail}`;
  }
  return { checks: checks, overall: overall, summaryText: summaryText };
}

/** 解析 POST /sync/conflicts 响应 */
function parseConflictsResponse(text: string): ParsedConflicts {
  let obj: Record<string, Object>;
  try {
    obj = JSON.parse(text) as Record<string, Object>;
  } catch (e) {
    throw new AgentError('SYNC_BAD_RESPONSE', '冲突列表接口返回了无法解析的 JSON');
  }
  if (obj === null || typeof obj !== 'object') {
    throw new AgentError('SYNC_BAD_RESPONSE', '冲突列表接口返回格式异常');
  }
  if (obj['ok'] === false) {
    const m: string = agentBackendMessage(text);
    const code: string = agentGetString(obj, 'code');
    const baseMsg: string = m.length > 0 ? m : '冲突列表接口返回失败';
    throw new AgentError('SYNC_CONFLICTS_REJECTED', code.length > 0 ? `${baseMsg}（${code}）` : baseMsg);
  }
  const rawConflicts: Object = obj['conflicts'];
  if (!Array.isArray(rawConflicts)) {
    throw new AgentError('SYNC_BAD_RESPONSE', '冲突列表接口响应缺少 conflicts 数组');
  }
  const conflicts: SyncConflict[] = [];
  const arr: Object[] = rawConflicts as Object[];
  for (let i: number = 0; i < arr.length; i++) {
    const item: Object = arr[i];
    if (typeof item !== 'object' || item === null) {
      continue;
    }
    const rec: Record<string, Object> = item as Record<string, Object>;
    const id: string = agentGetString(rec, 'id');
    const title: string = agentGetString(rec, 'title');
    if (id.length === 0 && title.length === 0) {
      continue;
    }
    conflicts.push({
      id: id,
      source: agentGetString(rec, 'source'),
      table: agentGetString(rec, 'table'),
      recordRef: agentGetString(rec, 'record_ref'),
      caseId: agentGetString(rec, 'case_id'),
      kind: agentGetString(rec, 'kind'),
      title: title,
      summary: valueToText(rec['summary'], 1200),
      local: valueToText(rec['local'], MAX_VALUE_CHARS),
      remote: valueToText(rec['remote'], MAX_VALUE_CHARS),
      severity: agentGetString(rec, 'severity'),
      status: agentGetString(rec, 'status'),
      evidenceCount: readNum(rec, ['evidence_count'], -1)
    });
  }

  let countOpen: number = -1;
  let countResolved: number = -1;
  let sevHigh: number = -1;
  let sevMedium: number = -1;
  let sevLow: number = -1;
  let bySourceText: string = '';
  const countsObj: Object = obj['counts'];
  if (typeof countsObj === 'object' && countsObj !== null && !Array.isArray(countsObj)) {
    const cr: Record<string, Object> = countsObj as Record<string, Object>;
    countOpen = readNum(cr, ['open'], -1);
    countResolved = readNum(cr, ['resolved'], -1);
    const bySev: Object = cr['by_severity'];
    sevHigh = severityRankText(bySev, 'high');
    sevMedium = severityRankText(bySev, 'medium');
    sevLow = severityRankText(bySev, 'low');
    bySourceText = mapSummaryText(cr['by_source']);
  }
  // 缺失 counts 时按真实列表统计（如实派生，不编造）
  if (countOpen < 0 || countResolved < 0) {
    let openN: number = 0;
    let resolvedN: number = 0;
    let highN: number = 0;
    let medN: number = 0;
    let lowN: number = 0;
    for (let i: number = 0; i < conflicts.length; i++) {
      const st: string = conflicts[i].status.trim().toLowerCase();
      if (st === 'resolved') {
        resolvedN++;
      } else {
        openN++;
      }
      const sv: string = conflicts[i].severity.trim().toLowerCase();
      if (sv === 'high') {
        highN++;
      } else if (sv === 'medium') {
        medN++;
      } else if (sv === 'low') {
        lowN++;
      }
    }
    if (countOpen < 0) {
      countOpen = openN;
    }
    if (countResolved < 0) {
      countResolved = resolvedN;
    }
    if (sevHigh < 0) {
      sevHigh = highN;
    }
    if (sevMedium < 0) {
      sevMedium = medN;
    }
    if (sevLow < 0) {
      sevLow = lowN;
    }
  }

  let total: number = readNum(obj, ['total'], -1);
  if (total < conflicts.length) {
    total = conflicts.length;
  }

  const warnings: string[] = [];
  const rawWarnings: Object = obj['warnings'];
  if (Array.isArray(rawWarnings)) {
    const wArr: Object[] = rawWarnings as Object[];
    for (let i: number = 0; i < wArr.length; i++) {
      const ws: string = valueToText(wArr[i], 300);
      if (ws.length > 0) {
        warnings.push(ws);
      }
    }
  }

  return {
    conflicts: conflicts,
    total: total,
    countOpen: countOpen,
    countResolved: countResolved,
    sevHigh: sevHigh,
    sevMedium: sevMedium,
    sevLow: sevLow,
    bySourceText: bySourceText,
    summary: valueToText(obj['summary'], 1200),
    warnings: warnings,
    requiresHumanReview: readBool(obj, ['requires_human_review'])
  };
}

@Component
export struct SyncStatusPage {
  /** 关闭回调：由 Index 浮层传入（返回上一页） */
  onClose: () => void = (): void => {};

  /* ================= 配置状态 ================= */
  @State private cfgBase: string = '';
  @State private cfgTokenSet: boolean = false;

  /* ================= 健康 / 队列状态 ================= */
  @State private checks: HealthCheckItem[] = [];
  @State private healthOverall: string = '';
  @State private healthSummaryText: string = '';
  @State private healthError: string = '';
  @State private healthLoading: boolean = false;
  @State private healthUpdatedAt: number = 0;
  private healthBusy: boolean = false;
  private healthGen: number = 0;
  private healthTimer: number = -1;

  /* ================= 冲突列表 ================= */
  @State private conflicts: SyncConflict[] = [];
  @State private conflictLoading: boolean = false;
  @State private listBusy: boolean = false;
  @State private isRefreshing: boolean = false;
  @State private conflictError: string = '';
  @State private conflictUpdatedAt: number = 0;
  @State private conflictTotal: number = 0;
  @State private countOpen: number = -1;
  @State private countResolved: number = -1;
  @State private sevHigh: number = -1;
  @State private sevMedium: number = -1;
  @State private sevLow: number = -1;
  @State private bySourceText: string = '';
  @State private conflictSummary: string = '';
  @State private conflictWarnings: string = '';
  @State private requiresHumanReview: boolean = false;
  @State private caseFilter: string = '';
  @State private appliedCaseId: string = '';
  private listGen: number = 0;

  /* ================= 展开 / 解决确认 / 提交状态 ================= */
  @State private expandedId: string = '';
  @State private confirmId: string = '';
  @State private confirmAction: string = '';
  @State private mergeValue: string = '';
  @State private noteInput: string = '';
  @State private resolvingId: string = '';
  @State private resolveError: string = '';
  @State private resolveErrorId: string = '';
  @State private resolveNotice: string = '';
  private resolveSeq: number = 0;

  private disposed: boolean = false;
  private scroller: Scroller = new Scroller();

  aboutToAppear(): void {
    this.disposed = false;
    this.startHealthTimer();
    void this.refreshAll(false);
  }

  aboutToDisappear(): void {
    this.disposed = true;
    this.healthGen++;
    this.listGen++;
    this.resolveSeq++;
    this.resolvingId = '';
    this.isRefreshing = false;
    // 在途请求已被代际号作废（其 finally 不会复位），显式复位 busy/loading 防止复用组件时卡死
    this.healthBusy = false;
    this.listBusy = false;
    this.healthLoading = false;
    this.conflictLoading = false;
    this.stopHealthTimer();
  }

  /* ================= 初始化与配置 ================= */

  private async ensureRepo(): Promise<void> {
    try {
      const ctx: common.UIAbilityContext = getContext(this) as common.UIAbilityContext;
      await agentRepo.ensureInit(ctx);
    } catch (e) {
      console.error(`[SyncStatus] agentRepo init: ${JSON.stringify(e)}`);
    }
  }

  private configError(cfg: AgentConfig): string {
    const base: string = trimSlash(cfg.baseUrl.trim());
    if (base.length === 0) {
      return '未配置犀照基础地址：请在「更多 → 设置 → 同步与令牌」填写并保存后重试';
    }
    const lower: string = base.toLowerCase();
    if (!lower.startsWith('http://') && !lower.startsWith('https://')) {
      return '犀照基础地址必须以 http:// 或 https:// 开头';
    }
    if (cfg.token.trim().length === 0) {
      return AGENT_TOKEN_REQUIRED_MESSAGE;
    }
    return '';
  }

  private configLine(): string {
    if (this.cfgBase.length === 0) {
      return '犀照服务：未配置基础地址（请到「更多 → 设置 → 同步与令牌」填写）';
    }
    const tokenPart: string = this.cfgTokenSet ? 'X-Sync-Token 已配置' : '未配置同步令牌（请到「更多 → 设置 → 同步与令牌」填写）';
    return `犀照服务：${this.cfgBase} · ${tokenPart}`;
  }

  /** 真实 HTTP 调用（GET / POST），带 X-Sync-Token；返回真实响应或真实错误原因 */
  private async callJson(method: http.RequestMethod, path: string, bodyText: string): Promise<HttpOutcome> {
    await this.ensureRepo();
    const cfg: AgentConfig = agentRepo.getConfig();
    this.cfgBase = cfg.baseUrl.trim();
    this.cfgTokenSet = cfg.token.trim().length > 0;
    const cfgErr: string = this.configError(cfg);
    if (cfgErr.length > 0) {
      return { ok: false, code: 0, text: '', error: cfgErr };
    }
    const base: string = trimSlash(cfg.baseUrl.trim());
    const header: Record<string, string> = {
      'Accept': 'application/json',
      'X-Sync-Token': cfg.token.trim()
    };
    if (method === http.RequestMethod.POST) {
      header['Content-Type'] = 'application/json';
    }
    const req: http.HttpRequest = http.createHttp();
    try {
      const url: string = `${base}${path}`;
      const res: http.HttpResponse = method === http.RequestMethod.POST
        ? await req.request(url, {
          method: http.RequestMethod.POST,
          header: header,
          extraData: bodyText,
          expectDataType: http.HttpDataType.STRING,
          connectTimeout: 8000,
          readTimeout: 20000
        })
        : await req.request(url, {
          method: http.RequestMethod.GET,
          header: header,
          expectDataType: http.HttpDataType.STRING,
          connectTimeout: 8000,
          readTimeout: 20000
        });
      const text: string = typeof res.result === 'string' ? res.result as string : '';
      if (res.responseCode !== 200) {
        const detail: string = agentBackendMessage(text);
        return {
          ok: false,
          code: res.responseCode,
          text: text,
          error: agentHttpMessage(res.responseCode, detail)
        };
      }
      return { ok: true, code: res.responseCode, text: text, error: '' };
    } catch (e) {
      return {
        ok: false,
        code: 0,
        text: '',
        error: `网络请求失败：${agentErrorMessage(e)}。请检查网络连接、犀照基础地址与证书。`
      };
    } finally {
      req.destroy();
    }
  }

  /* ================= 生命周期：健康状态定时刷新 ================= */

  private startHealthTimer(): void {
    this.stopHealthTimer();
    this.healthTimer = setInterval((): void => {
      if (this.disposed || this.healthBusy) {
        return;
      }
      void this.loadHealth(false);
    }, HEALTH_POLL_MS);
  }

  private stopHealthTimer(): void {
    if (this.healthTimer >= 0) {
      clearInterval(this.healthTimer);
      this.healthTimer = -1;
    }
  }

  /* ================= 数据加载 ================= */

  private async refreshAll(manual: boolean): Promise<void> {
    await this.ensureRepo();
    if (this.disposed) {
      this.isRefreshing = false;
      return;
    }
    await Promise.all([this.loadHealth(manual), this.loadConflicts(manual)]);
    if (this.disposed) {
      return;
    }
    this.isRefreshing = false;
    if (manual) {
      if (this.conflictError.length === 0 && this.healthError.length === 0) {
        promptAction.showToast({ message: `已刷新：冲突 ${this.conflicts.length} 条` });
      } else {
        promptAction.showToast({ message: '刷新完成，部分接口返回错误（已显示真实原因）' });
      }
    }
  }

  private onPullRefresh(): void {
    if (this.listBusy || this.healthBusy) {
      this.isRefreshing = false;
      return;
    }
    this.isRefreshing = true;
    void this.refreshAll(true);
  }

  private retryRefresh(): void {
    if (this.isRefreshing) {
      return;
    }
    void this.refreshAll(true);
  }

  private async loadHealth(manual: boolean): Promise<void> {
    if (this.healthBusy) {
      return;
    }
    this.healthBusy = true;
    this.healthGen++;
    const gen: number = this.healthGen;
    this.healthLoading = true;
    try {
      const outcome: HttpOutcome = await this.callJson(http.RequestMethod.GET, '/system/health', '');
      if (this.disposed || gen !== this.healthGen) {
        return;
      }
      if (!outcome.ok) {
        throw new AgentError('SYNC_HEALTH_HTTP', outcome.error);
      }
      const parsed: ParsedHealth = parseHealth(outcome.text);
      this.checks = parsed.checks;
      this.healthOverall = parsed.overall;
      this.healthSummaryText = parsed.summaryText;
      this.healthError = '';
      this.healthUpdatedAt = Date.now();
    } catch (e) {
      if (this.disposed || gen !== this.healthGen) {
        return;
      }
      this.healthError = agentErrorMessage(e);
    } finally {
      if (gen === this.healthGen) {
        this.healthBusy = false;
        if (!this.disposed) {
          this.healthLoading = false;
        }
      }
    }
  }

  private reloadConflicts(): void {
    if (this.listBusy) {
      return;
    }
    void this.loadConflicts(true);
  }

  private async loadConflicts(manual: boolean): Promise<void> {
    if (this.listBusy) {
      return;
    }
    this.listBusy = true;
    this.listGen++;
    const gen: number = this.listGen;
    this.conflictError = '';
    this.conflictLoading = true;
    const filterId: string = this.caseFilter.trim();
    this.appliedCaseId = filterId;
    try {
      const body: Record<string, Object> = {};
      body['source'] = 'all';
      body['limit'] = MAX_CONFLICTS;
      if (filterId.length > 0) {
        body['case_id'] = filterId;
      }
      const outcome: HttpOutcome = await this.callJson(http.RequestMethod.POST, '/sync/conflicts', JSON.stringify(body));
      if (this.disposed || gen !== this.listGen) {
        return;
      }
      if (!outcome.ok) {
        throw new AgentError('SYNC_CONFLICTS_HTTP', outcome.error);
      }
      const parsed: ParsedConflicts = parseConflictsResponse(outcome.text);
      this.conflicts = parsed.conflicts;
      this.conflictTotal = parsed.total;
      this.countOpen = parsed.countOpen;
      this.countResolved = parsed.countResolved;
      this.sevHigh = parsed.sevHigh;
      this.sevMedium = parsed.sevMedium;
      this.sevLow = parsed.sevLow;
      this.bySourceText = parsed.bySourceText;
      this.conflictSummary = parsed.summary;
      this.conflictWarnings = parsed.warnings.join('；');
      this.requiresHumanReview = parsed.requiresHumanReview;
      this.conflictError = '';
      this.conflictUpdatedAt = Date.now();
      if (manual && !this.disposed) {
        promptAction.showToast({ message: `冲突列表已更新：${this.conflicts.length} 条` });
      }
    } catch (e) {
      if (this.disposed || gen !== this.listGen) {
        return;
      }
      this.conflictError = agentErrorMessage(e);
    } finally {
      if (gen === this.listGen) {
        this.listBusy = false;
        if (!this.disposed) {
          this.conflictLoading = false;
        }
      }
    }
  }

  /* ================= 冲突解决（人工合并） ================= */

  private beginConfirm(c: SyncConflict, action: string): void {
    if (this.resolvingId.length > 0) {
      return;
    }
    if (c.id.length === 0) {
      this.resolveError = '该冲突缺少 id，无法提交解决';
      this.resolveErrorId = '';
      promptAction.showToast({ message: '该冲突缺少 id，无法提交解决' });
      return;
    }
    this.confirmId = c.id;
    this.confirmAction = action;
    this.mergeValue = '';
    this.noteInput = '';
    this.resolveError = '';
    this.resolveErrorId = '';
  }

  private clearConfirm(): void {
    this.confirmId = '';
    this.confirmAction = '';
    this.mergeValue = '';
    this.noteInput = '';
  }

  private actionLabel(action: string): string {
    const a: string = action.trim().toLowerCase();
    if (a === 'local') {
      return '保留本地（local）';
    }
    if (a === 'remote') {
      return '保留远端（remote）';
    }
    if (a === 'merged') {
      return '合并（merged）';
    }
    if (a === 'ignore') {
      return '忽略（ignore）';
    }
    return action.length > 0 ? action : '未知操作';
  }

  private async resolveConflict(c: SyncConflict): Promise<void> {
    if (this.resolvingId.length > 0) {
      return;
    }
    const action: string = this.confirmAction;
    if (action.length === 0) {
      return;
    }
    if (c.id.length === 0) {
      this.resolveError = '该冲突缺少 id，无法提交解决';
      this.resolveErrorId = '';
      return;
    }
    this.resolvingId = c.id;
    this.resolveError = '';
    this.resolveErrorId = '';
    this.resolveSeq++;
    const seq: number = this.resolveSeq;
    const body: Record<string, Object> = {};
    body['id'] = c.id;
    body['resolution'] = action;
    body['actor'] = 'wenjian';
    const mv: string = this.mergeValue.trim();
    if (mv.length > 0) {
      body['merged_value'] = mv;
    }
    const note: string = this.noteInput.trim();
    if (note.length > 0) {
      body['note'] = note;
    }
    const outcome: HttpOutcome = await this.callJson(http.RequestMethod.POST, '/sync/resolve', JSON.stringify(body));
    if (this.disposed || seq !== this.resolveSeq) {
      return;
    }
    if (!outcome.ok) {
      this.resolvingId = '';
      this.resolveError = outcome.error;
      this.resolveErrorId = c.id;
      promptAction.showToast({ message: '解决冲突失败，已显示真实原因' });
      return;
    }
    let resp: Record<string, Object> | null = null;
    try {
      resp = JSON.parse(outcome.text) as Record<string, Object>;
    } catch (e) {
      resp = null;
    }
    if (resp === null || typeof resp !== 'object') {
      this.resolvingId = '';
      const snippet: string = outcome.text.length > 120 ? outcome.text.substring(0, 120) + '…' : outcome.text;
      this.resolveError = `解决接口返回了无法解析的 JSON：${snippet}`;
      this.resolveErrorId = c.id;
      promptAction.showToast({ message: '解决冲突失败：响应无法解析' });
      return;
    }
    if (resp['ok'] !== true) {
      this.resolvingId = '';
      const m: string = agentBackendMessage(outcome.text);
      const code: string = agentGetString(resp, 'code');
      const baseMsg: string = m.length > 0 ? m : '解决接口返回失败';
      this.resolveError = code.length > 0 ? `${baseMsg}（${code}）` : baseMsg;
      this.resolveErrorId = c.id;
      promptAction.showToast({ message: '解决冲突失败，已显示真实原因' });
      return;
    }
    const backendMsg: string = agentGetString(resp, 'message');
    const resolvedOk: boolean = resp['resolved'] === true;
    const auditOk: boolean = resp['audit'] === true;
    const resVal: string = agentGetString(resp, 'resolution');
    this.resolvingId = '';
    this.resolveError = '';
    this.resolveErrorId = '';
    this.clearConfirm();
    const title: string = c.title.length > 0 ? c.title : (c.id.length > 0 ? c.id : '冲突');
    const parts: string[] = [];
    parts.push(`已处理「${title}」：${this.actionLabel(resVal.length > 0 ? resVal : action)}`);
    if (!resolvedOk) {
      parts.push('后端未返回 resolved=true');
    }
    if (auditOk) {
      parts.push('已写入审计');
    }
    if (backendMsg.length > 0) {
      parts.push(backendMsg);
    }
    this.resolveNotice = parts.join(' · ');
    promptAction.showToast({ message: backendMsg.length > 0 ? backendMsg : '冲突解决已提交' });
    // 刷新冲突列表（保持当前筛选条件）
    void this.loadConflicts(false);
  }

  /* ================= 展示辅助 ================= */

  private toggleExpand(id: string): void {
    if (id.length === 0) {
      return;
    }
    this.expandedId = this.expandedId === id ? '' : id;
  }

  private isExpanded(id: string): boolean {
    return id.length > 0 && this.expandedId === id;
  }

  private checkNameLabel(name: string): string {
    const n: string = name.trim().toLowerCase();
    if (n === 'database') {
      return '数据库（database）';
    }
    if (n === 'audit_chain') {
      return '审计哈希链（audit_chain）';
    }
    if (n === 'agent_queue') {
      return 'Agent 队列（agent_queue）';
    }
    if (n === 'ingest_queue') {
      return '入库队列（ingest_queue）';
    }
    if (n === 'plugins_scripts') {
      return '插件脚本（plugins_scripts）';
    }
    if (n === 'ocr_scripts') {
      return 'OCR 脚本（ocr_scripts）';
    }
    if (n === 'ocr_tools') {
      return 'OCR 工具（ocr_tools）';
    }
    if (n === 'llm_config') {
      return '大模型配置（llm_config）';
    }
    if (n === 'storage') {
      return '存储空间（storage）';
    }
    return name;
  }

  private healthStatusLabel(status: string): string {
    const s: string = status.trim().toLowerCase();
    if (s === 'ok') {
      return '正常';
    }
    if (s === 'warn' || s === 'warning') {
      return '警告';
    }
    if (s === 'fail' || s === 'error') {
      return '异常';
    }
    return status.length > 0 ? status : '未知';
  }

  private healthStatusFg(status: string): string {
    const s: string = status.trim().toLowerCase();
    if (s === 'ok') {
      return Theme.SUCCESS;
    }
    if (s === 'warn' || s === 'warning') {
      return Theme.WARNING;
    }
    if (s === 'fail' || s === 'error') {
      return Theme.ERROR;
    }
    return Theme.TEXT_SECONDARY;
  }

  private healthStatusBg(status: string): string {
    const s: string = status.trim().toLowerCase();
    if (s === 'ok') {
      return 'rgba(16,185,129,0.14)';
    }
    if (s === 'warn' || s === 'warning') {
      return 'rgba(245,158,11,0.16)';
    }
    if (s === 'fail' || s === 'error') {
      return 'rgba(239,68,68,0.14)';
    }
    return 'rgba(148,163,184,0.16)';
  }

  private healthOverallLabel(): string {
    const s: string = this.healthOverall.trim().toLowerCase();
    if (s === 'ok') {
      return '健康：正常';
    }
    if (s === 'warn' || s === 'warning') {
      return '健康：警告';
    }
    if (s === 'fail' || s === 'error') {
      return '健康：异常';
    }
    return this.healthOverall.length > 0 ? `健康：${this.healthOverall}` : '';
  }

  private severityLabel(sev: string): string {
    const s: string = sev.trim().toLowerCase();
    if (s === 'high') {
      return '高';
    }
    if (s === 'medium') {
      return '中';
    }
    if (s === 'low') {
      return '低';
    }
    return sev.length > 0 ? sev : '未分级';
  }

  private severityFg(sev: string): string {
    const s: string = sev.trim().toLowerCase();
    if (s === 'high') {
      return Theme.ERROR;
    }
    if (s === 'medium') {
      return Theme.WARNING;
    }
    if (s === 'low') {
      return Theme.QUANTUM_BLUE;
    }
    return Theme.TEXT_SECONDARY;
  }

  private severityBg(sev: string): string {
    const s: string = sev.trim().toLowerCase();
    if (s === 'high') {
      return 'rgba(239,68,68,0.14)';
    }
    if (s === 'medium') {
      return 'rgba(245,158,11,0.16)';
    }
    if (s === 'low') {
      return Theme.HALO_BLUE;
    }
    return 'rgba(148,163,184,0.16)';
  }

  private conflictStatusLabel(status: string): string {
    const s: string = status.trim().toLowerCase();
    if (s === 'open') {
      return '待处理';
    }
    if (s === 'resolved') {
      return '已解决';
    }
    return status.length > 0 ? status : '状态未知';
  }

  private conflictStatusFg(status: string): string {
    const s: string = status.trim().toLowerCase();
    if (s === 'open') {
      return Theme.WARNING;
    }
    if (s === 'resolved') {
      return Theme.SUCCESS;
    }
    return Theme.TEXT_SECONDARY;
  }

  private conflictStatusBg(status: string): string {
    const s: string = status.trim().toLowerCase();
    if (s === 'open') {
      return 'rgba(245,158,11,0.16)';
    }
    if (s === 'resolved') {
      return 'rgba(16,185,129,0.14)';
    }
    return 'rgba(148,163,184,0.16)';
  }

  private countText(n: number): string {
    return n >= 0 ? `${n}` : '—';
  }

  private filterLine(): string {
    if (this.appliedCaseId.length > 0) {
      return `当前筛选：案件 ${this.appliedCaseId} · 最多显示 ${MAX_CONFLICTS} 条`;
    }
    return `当前：全部案件 · 最多显示 ${MAX_CONFLICTS} 条`;
  }

  private footerText(): string {
    const shown: number = this.conflicts.length;
    const totalPart: string = this.conflictTotal > shown
      ? ` / 后端总数 ${this.conflictTotal} 条（已限制显示，可按案件 ID 过滤）`
      : ` 条（后端总数 ${this.conflictTotal}）`;
    const timePart: string = this.conflictUpdatedAt > 0 ? ` · 更新于 ${formatTs(this.conflictUpdatedAt)}` : '';
    return `已显示 ${shown}${totalPart}${timePart} · 数据来源：犀照 /sync/conflicts`;
  }

  private healthTimeText(): string {
    if (this.healthUpdatedAt <= 0) {
      return '';
    }
    return `更新于 ${formatTs(this.healthUpdatedAt)}`;
  }

  /* ================= UI ================= */

  @Builder
  topBar() {
    Row({ space: 10 }) {
      Button('返回')
        .fontSize(13)
        .height(34)
        .fontColor(Theme.TEXT_PRIMARY)
        .backgroundColor('rgba(255,255,255,0.8)')
        .border({ width: 1, color: Theme.GLASS_BORDER })
        .borderRadius(12)
        .onClick((): void => {
          this.onClose();
        })
      Column({ space: 1 }) {
        Text('同步与冲突中心')
          .fontSize(21)
          .fontWeight(FontWeight.Bold)
          .fontColor(Theme.TEXT_PRIMARY)
        Text('跨端同步健康 · 待处理冲突 · 人工合并（写操作留痕审计）')
          .fontSize(10)
          .fontColor(Theme.TEXT_SECONDARY)
          .maxLines(1)
          .textOverflow({ overflow: TextOverflow.Ellipsis })
      }
      .alignItems(HorizontalAlign.Start)
      .layoutWeight(1)
      Button(this.isRefreshing || this.listBusy || this.healthBusy ? '刷新中…' : '刷新')
        .fontSize(13)
        .fontWeight(FontWeight.Medium)
        .height(34)
        .fontColor('#FFFFFF')
        .backgroundColor(Theme.QUANTUM_BLUE)
        .borderRadius(12)
        .enabled(!this.isRefreshing)
        .onClick((): void => {
          this.retryRefresh();
        })
    }
    .width('100%')
    .padding({ top: 6 })
    .alignItems(VerticalAlign.Center)
  }

  @Builder
  healthCard() {
    Column({ space: 6 }) {
      Row({ space: 6 }) {
        Text('同步健康 · 队列状态')
          .fontSize(13)
          .fontWeight(FontWeight.Medium)
          .fontColor(Theme.TEXT_PRIMARY)
        Blank()
        if (this.healthOverall.length > 0) {
          Text(this.healthOverallLabel())
            .fontSize(10)
            .fontColor(this.healthStatusFg(this.healthOverall))
            .padding({ left: 7, right: 7, top: 2, bottom: 2 })
            .backgroundColor(this.healthStatusBg(this.healthOverall))
            .borderRadius(8)
            .maxLines(1)
        }
        if (this.healthLoading) {
          Text('检测中…')
            .fontSize(10)
            .fontColor(Theme.TEXT_TERTIARY)
        }
      }
      .width('100%')
      .alignItems(VerticalAlign.Center)

      Text(this.configLine())
        .fontSize(10)
        .fontColor(this.cfgBase.length > 0 && this.cfgTokenSet ? Theme.TEXT_SECONDARY : Theme.WARNING)
        .width('100%')
        .maxLines(2)
        .textOverflow({ overflow: TextOverflow.Ellipsis })

      if (this.healthError.length > 0) {
        Column({ space: 5 }) {
          Text(`健康检查失败：${this.healthError}`)
            .fontSize(11)
            .fontColor(Theme.ERROR)
            .width('100%')
            .maxLines(4)
            .textOverflow({ overflow: TextOverflow.Ellipsis })
          Row({ space: 8 }) {
            Text('重试')
              .fontSize(12)
              .fontWeight(FontWeight.Medium)
              .fontColor(Theme.QUANTUM_BLUE)
              .padding({ left: 12, right: 12, top: 6, bottom: 6 })
              .backgroundColor(Theme.HALO_BLUE)
              .borderRadius(10)
              .onClick((): void => {
                if (!this.healthBusy) {
                  void this.loadHealth(true);
                }
              })
          }
          .width('100%')
        }
        .width('100%')
        .padding(8)
        .backgroundColor('rgba(239,68,68,0.08)')
        .borderRadius(10)
        .border({ width: 1, color: 'rgba(239,68,68,0.25)' })
      } else if (this.healthLoading && this.checks.length === 0) {
        Row({ space: 8 }) {
          LoadingProgress()
            .width(18)
            .height(18)
            .color(Theme.QUANTUM_BLUE)
          Text('正在读取犀照健康检查（/system/health）…')
            .fontSize(11)
            .fontColor(Theme.TEXT_SECONDARY)
        }
        .width('100%')
        .alignItems(VerticalAlign.Center)
      } else if (this.checks.length === 0) {
        Text(this.cfgBase.length === 0
          ? '未配置犀照服务地址，无法读取健康状态。请在「更多 → 设置 → 同步与令牌」填写后重试。'
          : '尚未获取健康检查数据，请点击刷新重试。')
          .fontSize(11)
          .fontColor(Theme.TEXT_SECONDARY)
          .width('100%')
          .maxLines(3)
          .textOverflow({ overflow: TextOverflow.Ellipsis })
      } else {
        if (this.healthSummaryText.length > 0) {
          Text(this.healthSummaryText)
            .fontSize(10)
            .fontColor(Theme.TEXT_TERTIARY)
            .width('100%')
            .maxLines(2)
            .textOverflow({ overflow: TextOverflow.Ellipsis })
        }
        ForEach(this.checks, (ck: HealthCheckItem, index: number) => {
          Column({ space: 2 }) {
            Row({ space: 6 }) {
              Text(this.checkNameLabel(ck.name))
                .fontSize(12)
                .fontWeight(FontWeight.Medium)
                .fontColor(Theme.TEXT_PRIMARY)
                .layoutWeight(1)
                .maxLines(1)
                .textOverflow({ overflow: TextOverflow.Ellipsis })
              Text(this.healthStatusLabel(ck.status))
                .fontSize(9)
                .fontColor(this.healthStatusFg(ck.status))
                .padding({ left: 6, right: 6, top: 1, bottom: 1 })
                .backgroundColor(this.healthStatusBg(ck.status))
                .borderRadius(6)
                .maxLines(1)
            }
            .width('100%')
            .alignItems(VerticalAlign.Center)
            if (ck.detail.length > 0) {
              Text(ck.detail)
                .fontSize(10)
                .fontColor(Theme.TEXT_SECONDARY)
                .width('100%')
                .maxLines(2)
                .textOverflow({ overflow: TextOverflow.Ellipsis })
            }
          }
          .width('100%')
          .padding(7)
          .backgroundColor('#FFFFFF')
          .borderRadius(9)
          .border({ width: 1, color: Theme.GLASS_BORDER })
        }, (ck: HealthCheckItem, index: number): string => `${ck.name}_${ck.status}_${index}`)
        if (this.healthTimeText().length > 0) {
          Text(`健康检查${this.healthTimeText()} · 每 ${HEALTH_POLL_MS / 1000}s 自动刷新`)
            .fontSize(9)
            .fontColor(Theme.TEXT_TERTIARY)
            .width('100%')
        }
      }
    }
    .width('100%')
    .padding(10)
    .backgroundColor(Theme.GLASS_STRONG)
    .borderRadius(14)
    .border({ width: 1, color: Theme.GLASS_BORDER })
    .shadow({ radius: 8, color: Theme.SHADOW, offsetY: 2 })
  }

  @Builder
  conflictHeader() {
    Column({ space: 6 }) {
      Row({ space: 8 }) {
        Text('同步冲突')
          .fontSize(13)
          .fontWeight(FontWeight.Medium)
          .fontColor(Theme.TEXT_PRIMARY)
        Blank()
        if (this.conflictLoading || this.listBusy) {
          Text('加载中…')
            .fontSize(10)
            .fontColor(Theme.TEXT_TERTIARY)
        } else if (this.conflictTotal > 0) {
          Text(`共 ${this.conflictTotal} 条`)
            .fontSize(10)
            .fontColor(Theme.TEXT_TERTIARY)
        }
      }
      .width('100%')
      .alignItems(VerticalAlign.Center)

      if (this.conflictUpdatedAt > 0 || this.countOpen >= 0 || this.countResolved >= 0) {
        Flex({ wrap: FlexWrap.Wrap, justifyContent: FlexAlign.Start, alignItems: ItemAlign.Center }) {
          Text(`待处理 ${this.countText(this.countOpen)}`)
            .fontSize(11)
            .fontColor(Theme.WARNING)
            .padding({ left: 8, right: 8, top: 3, bottom: 3 })
            .backgroundColor('rgba(245,158,11,0.16)')
            .borderRadius(8)
            .margin({ right: 6, bottom: 4 })
          Text(`已解决 ${this.countText(this.countResolved)}`)
            .fontSize(11)
            .fontColor(Theme.SUCCESS)
            .padding({ left: 8, right: 8, top: 3, bottom: 3 })
            .backgroundColor('rgba(16,185,129,0.14)')
            .borderRadius(8)
            .margin({ right: 6, bottom: 4 })
          if (this.sevHigh >= 0) {
            Text(`高 ${this.sevHigh}`)
              .fontSize(11)
              .fontColor(Theme.ERROR)
              .padding({ left: 8, right: 8, top: 3, bottom: 3 })
              .backgroundColor('rgba(239,68,68,0.14)')
              .borderRadius(8)
              .margin({ right: 6, bottom: 4 })
          }
          if (this.sevMedium >= 0) {
            Text(`中 ${this.sevMedium}`)
              .fontSize(11)
              .fontColor(Theme.WARNING)
              .padding({ left: 8, right: 8, top: 3, bottom: 3 })
              .backgroundColor('rgba(245,158,11,0.16)')
              .borderRadius(8)
              .margin({ right: 6, bottom: 4 })
          }
          if (this.sevLow >= 0) {
            Text(`低 ${this.sevLow}`)
              .fontSize(11)
              .fontColor(Theme.QUANTUM_BLUE)
              .padding({ left: 8, right: 8, top: 3, bottom: 3 })
              .backgroundColor(Theme.HALO_BLUE)
              .borderRadius(8)
              .margin({ right: 6, bottom: 4 })
          }
        }
        .width('100%')
      }

      if (this.bySourceText.length > 0) {
        Text(`按来源：${this.bySourceText}`)
          .fontSize(10)
          .fontColor(Theme.TEXT_SECONDARY)
          .width('100%')
          .maxLines(2)
          .textOverflow({ overflow: TextOverflow.Ellipsis })
      }
      if (this.conflictSummary.length > 0) {
        Text(this.conflictSummary)
          .fontSize(10)
          .fontColor(Theme.TEXT_SECONDARY)
          .width('100%')
          .maxLines(3)
          .textOverflow({ overflow: TextOverflow.Ellipsis })
      }
      if (this.conflictWarnings.length > 0) {
        Text(`提示：${this.conflictWarnings}`)
          .fontSize(10)
          .fontColor(Theme.WARNING)
          .width('100%')
          .maxLines(3)
          .textOverflow({ overflow: TextOverflow.Ellipsis })
      }
      if (this.requiresHumanReview) {
        Text('后端标记：需要人工复核（requires_human_review）。请逐条核对本地/远端值后再提交解决。')
          .fontSize(10)
          .fontColor(Theme.WARNING)
          .width('100%')
          .maxLines(2)
          .textOverflow({ overflow: TextOverflow.Ellipsis })
      }
    }
    .width('100%')
    .padding(10)
    .backgroundColor(Theme.GLASS_CARD)
    .borderRadius(14)
    .border({ width: 1, color: Theme.GLASS_BORDER })
  }

  @Builder
  filterPanel() {
    Column({ space: 4 }) {
      Row({ space: 6 }) {
        TextInput({ placeholder: '按案件 ID 过滤（留空=全部）', text: this.caseFilter })
          .fontSize(13)
          .height(38)
          .layoutWeight(1)
          .backgroundColor('#FFFFFF')
          .borderRadius(10)
          .border({ width: 1, color: Theme.GLASS_BORDER })
          .onChange((value: string): void => {
            this.caseFilter = value;
          })
        Button(this.listBusy ? '查询中…' : '查询')
          .fontSize(12)
          .fontWeight(FontWeight.Medium)
          .fontColor('#FFFFFF')
          .backgroundColor(this.listBusy ? Theme.TEXT_TERTIARY : Theme.QUANTUM_BLUE)
          .borderRadius(10)
          .height(38)
          .enabled(!this.listBusy)
          .onClick((): void => {
            this.reloadConflicts();
          })
        if (this.caseFilter.length > 0) {
          Button('清除')
            .fontSize(12)
            .fontColor(Theme.TEXT_SECONDARY)
            .backgroundColor('#FFFFFF')
            .border({ width: 1, color: Theme.GLASS_BORDER })
            .borderRadius(10)
            .height(38)
            .enabled(!this.listBusy)
            .onClick((): void => {
              this.caseFilter = '';
              this.reloadConflicts();
            })
        }
      }
      .width('100%')
      .alignItems(VerticalAlign.Center)

      Text(this.filterLine())
        .fontSize(10)
        .fontColor(Theme.TEXT_TERTIARY)
        .width('100%')
        .maxLines(1)
        .textOverflow({ overflow: TextOverflow.Ellipsis })
    }
    .width('100%')
  }

  @Builder
  resolveButton(c: SyncConflict, action: string, label: string, fg: string, bg: string) {
    Button(label)
      .fontSize(11)
      .fontWeight(FontWeight.Medium)
      .fontColor(fg)
      .backgroundColor(bg)
      .border({ width: 1, color: Theme.GLASS_BORDER })
      .borderRadius(10)
      .height(32)
      .enabled(this.resolvingId.length === 0)
      .margin({ right: 6, bottom: 6 })
      .onClick((): void => {
        this.beginConfirm(c, action);
      })
  }

  @Builder
  conflictCard(c: SyncConflict, index: number) {
    Column({ space: 6 }) {
      Row({ space: 6 }) {
        Text(`严重度：${this.severityLabel(c.severity)}`)
          .fontSize(9)
          .fontColor(this.severityFg(c.severity))
          .padding({ left: 6, right: 6, top: 2, bottom: 2 })
          .backgroundColor(this.severityBg(c.severity))
          .borderRadius(6)
          .maxLines(1)
        Text(this.conflictStatusLabel(c.status))
          .fontSize(9)
          .fontColor(this.conflictStatusFg(c.status))
          .padding({ left: 6, right: 6, top: 2, bottom: 2 })
          .backgroundColor(this.conflictStatusBg(c.status))
          .borderRadius(6)
          .maxLines(1)
        if (c.kind.length > 0) {
          Text(c.kind)
            .fontSize(9)
            .fontColor(Theme.ACCENT_PURPLE)
            .padding({ left: 6, right: 6, top: 2, bottom: 2 })
            .backgroundColor(Theme.HALO_PURPLE)
            .borderRadius(6)
            .maxLines(1)
            .textOverflow({ overflow: TextOverflow.Ellipsis })
            .constraintSize({ maxWidth: 120 })
        }
        Blank()
        if (c.source.length > 0) {
          Text(c.source)
            .fontSize(9)
            .fontColor(Theme.TEXT_TERTIARY)
            .maxLines(1)
            .textOverflow({ overflow: TextOverflow.Ellipsis })
            .constraintSize({ maxWidth: 90 })
        }
      }
      .width('100%')
      .alignItems(VerticalAlign.Center)

      Text(c.title.length > 0 ? c.title : '（未命名冲突）')
        .fontSize(14)
        .fontWeight(FontWeight.Medium)
        .fontColor(Theme.TEXT_PRIMARY)
        .width('100%')
        .maxLines(2)
        .textOverflow({ overflow: TextOverflow.Ellipsis })

      Text(`表：${c.table.length > 0 ? c.table : '—'} · 记录：${c.recordRef.length > 0 ? c.recordRef : '—'}`)
        .fontSize(10)
        .fontColor(Theme.TEXT_SECONDARY)
        .width('100%')
        .maxLines(2)
        .textOverflow({ overflow: TextOverflow.Ellipsis })
      Text(`案件：${c.caseId.length > 0 ? c.caseId : '（未关联案件）'}${c.evidenceCount >= 0 ? ` · 关联证据 ${c.evidenceCount}` : ''}${c.id.length > 0 ? ` · 冲突ID ${c.id}` : ''}`)
        .fontSize(10)
        .fontColor(Theme.TEXT_SECONDARY)
        .width('100%')
        .maxLines(2)
        .textOverflow({ overflow: TextOverflow.Ellipsis })

      if (c.summary.length > 0) {
        Text(c.summary)
          .fontSize(11)
          .fontColor(Theme.TEXT_PRIMARY)
          .width('100%')
          .maxLines(this.isExpanded(c.id) ? 8 : 2)
          .textOverflow({ overflow: TextOverflow.Ellipsis })
      }

      // 本地值 vs 远端值
      Column({ space: 4 }) {
        Row({ space: 6 }) {
          Text('本地值（local）')
            .fontSize(10)
            .fontWeight(FontWeight.Medium)
            .fontColor(Theme.QUANTUM_BLUE)
          Blank()
          if (c.local.length > 0 || c.remote.length > 0) {
            Text(this.isExpanded(c.id) ? '收起详情' : '展开详情')
              .fontSize(10)
              .fontColor(Theme.QUANTUM_BLUE)
              .padding({ left: 7, right: 7, top: 2, bottom: 2 })
              .backgroundColor(Theme.HALO_BLUE)
              .borderRadius(6)
              .onClick((): void => {
                this.toggleExpand(c.id);
              })
          }
        }
        .width('100%')
        .alignItems(VerticalAlign.Center)

        Text(c.local.length > 0 ? c.local : '（空）')
          .fontSize(11)
          .fontColor(c.local.length > 0 ? Theme.TEXT_PRIMARY : Theme.TEXT_TERTIARY)
          .width('100%')
          .padding(6)
          .backgroundColor('#FFFFFF')
          .borderRadius(8)
          .border({ width: 1, color: Theme.GLASS_BORDER })
          .maxLines(this.isExpanded(c.id) ? 24 : 3)
          .textOverflow({ overflow: TextOverflow.Ellipsis })

        Text('远端值（remote）')
          .fontSize(10)
          .fontWeight(FontWeight.Medium)
          .fontColor(Theme.ACCENT_PURPLE)
          .width('100%')

        Text(c.remote.length > 0 ? c.remote : '（空）')
          .fontSize(11)
          .fontColor(c.remote.length > 0 ? Theme.TEXT_PRIMARY : Theme.TEXT_TERTIARY)
          .width('100%')
          .padding(6)
          .backgroundColor('#F6F3FF')
          .borderRadius(8)
          .border({ width: 1, color: Theme.GLASS_BORDER })
          .maxLines(this.isExpanded(c.id) ? 24 : 3)
          .textOverflow({ overflow: TextOverflow.Ellipsis })
      }
      .width('100%')
      .padding(7)
      .backgroundColor(Theme.BG_SOFT)
      .borderRadius(10)
      .border({ width: 1, color: Theme.GLASS_BORDER })

      // 解决操作（仅 open 状态）
      if (c.status.trim().toLowerCase() === 'open') {
        if (this.confirmId === c.id && this.confirmAction.length > 0) {
          Column({ space: 6 }) {
            Text(`确认对「${c.title.length > 0 ? c.title : c.id}」执行：${this.actionLabel(this.confirmAction)}？提交后将写入犀照审计。`)
              .fontSize(11)
              .fontColor(Theme.TEXT_PRIMARY)
              .width('100%')
              .maxLines(3)
              .textOverflow({ overflow: TextOverflow.Ellipsis })
            if (this.confirmAction === 'merged') {
              TextInput({ placeholder: '合并值 merged_value（可选，填写最终合并内容）', text: this.mergeValue })
                .fontSize(12)
                .height(36)
                .backgroundColor('#FFFFFF')
                .borderRadius(9)
                .border({ width: 1, color: Theme.GLASS_BORDER })
                .enabled(this.resolvingId.length === 0)
                .onChange((value: string): void => {
                  this.mergeValue = value;
                })
            }
            TextInput({ placeholder: '备注 note（可选）', text: this.noteInput })
              .fontSize(12)
              .height(34)
              .backgroundColor('#FFFFFF')
              .borderRadius(9)
              .border({ width: 1, color: Theme.GLASS_BORDER })
              .enabled(this.resolvingId.length === 0)
              .onChange((value: string): void => {
                this.noteInput = value;
              })
            Row({ space: 8 }) {
              Button(this.resolvingId === c.id ? '提交中…' : '确认解决')
                .fontSize(12)
                .fontWeight(FontWeight.Medium)
                .fontColor('#FFFFFF')
                .backgroundColor(this.resolvingId === c.id ? Theme.TEXT_TERTIARY : Theme.SUCCESS)
                .borderRadius(10)
                .height(34)
                .enabled(this.resolvingId.length === 0)
                .onClick((): void => {
                  void this.resolveConflict(c);
                })
              Button('取消')
                .fontSize(12)
                .fontColor(Theme.TEXT_SECONDARY)
                .backgroundColor('#FFFFFF')
                .border({ width: 1, color: Theme.GLASS_BORDER })
                .borderRadius(10)
                .height(34)
                .enabled(this.resolvingId.length === 0)
                .onClick((): void => {
                  this.clearConfirm();
                })
            }
            .width('100%')
          }
          .width('100%')
          .padding(8)
          .backgroundColor('rgba(16,185,129,0.08)')
          .borderRadius(10)
          .border({ width: 1, color: 'rgba(16,185,129,0.3)' })
        } else {
          Flex({ wrap: FlexWrap.Wrap, justifyContent: FlexAlign.Start, alignItems: ItemAlign.Center }) {
            this.resolveButton(c, 'local', '保留本地', Theme.QUANTUM_BLUE, Theme.HALO_BLUE)
            this.resolveButton(c, 'remote', '保留远端', Theme.ACCENT_PURPLE, Theme.HALO_PURPLE)
            this.resolveButton(c, 'merged', '合并', Theme.ENERGY_CYAN, Theme.HALO_CYAN)
            this.resolveButton(c, 'ignore', '忽略', Theme.TEXT_SECONDARY, 'rgba(148,163,184,0.16)')
          }
          .width('100%')
        }
        if (this.resolveError.length > 0 && this.resolveErrorId === c.id) {
          Text(`解决失败：${this.resolveError}`)
            .fontSize(11)
            .fontColor(Theme.ERROR)
            .width('100%')
            .maxLines(4)
            .textOverflow({ overflow: TextOverflow.Ellipsis })
        }
      } else if (c.status.trim().toLowerCase() === 'resolved') {
        Text('该冲突已解决（如需重新处理请回到桌面端核对审计记录）。')
          .fontSize(10)
          .fontColor(Theme.TEXT_TERTIARY)
          .width('100%')
      }
    }
    .width('100%')
    .padding(12)
    .backgroundColor('#FFFFFF')
    .borderRadius(14)
    .border({ width: 1, color: Theme.GLASS_BORDER })
    .shadow({ radius: 8, color: 'rgba(15,23,42,0.05)', offsetY: 2 })
  }

  @Builder
  noticeBanner() {
    Row({ space: 8 }) {
      Text(this.resolveNotice)
        .fontSize(11)
        .fontColor(Theme.SUCCESS)
        .layoutWeight(1)
        .maxLines(4)
        .textOverflow({ overflow: TextOverflow.Ellipsis })
      Text('关闭')
        .fontSize(11)
        .fontColor(Theme.TEXT_SECONDARY)
        .padding({ left: 8, right: 8, top: 4, bottom: 4 })
        .backgroundColor('rgba(255,255,255,0.8)')
        .borderRadius(8)
        .onClick((): void => {
          this.resolveNotice = '';
        })
    }
    .width('100%')
    .padding(10)
    .backgroundColor('rgba(16,185,129,0.1)')
    .borderRadius(12)
    .border({ width: 1, color: 'rgba(16,185,129,0.3)' })
  }

  @Builder
  conflictErrorBox() {
    Column({ space: 6 }) {
      Text(`冲突列表加载失败：${this.conflictError}`)
        .fontSize(11)
        .fontColor(Theme.ERROR)
        .width('100%')
        .maxLines(4)
        .textOverflow({ overflow: TextOverflow.Ellipsis })
      Row({ space: 8 }) {
        Text('重试')
          .fontSize(12)
          .fontWeight(FontWeight.Medium)
          .fontColor(Theme.QUANTUM_BLUE)
          .padding({ left: 12, right: 12, top: 6, bottom: 6 })
          .backgroundColor(Theme.HALO_BLUE)
          .borderRadius(10)
          .onClick((): void => {
            this.reloadConflicts();
          })
      }
      .width('100%')
    }
    .width('100%')
    .padding(10)
    .backgroundColor('rgba(239,68,68,0.08)')
    .borderRadius(12)
    .border({ width: 1, color: 'rgba(239,68,68,0.25)' })
  }

  @Builder
  listLoadingBox() {
    Column({ space: 8 }) {
      LoadingProgress()
        .width(32)
        .height(32)
        .color(Theme.QUANTUM_BLUE)
      Text('正在从犀照拉取同步冲突（/sync/conflicts）…')
        .fontSize(12)
        .fontColor(Theme.TEXT_SECONDARY)
    }
    .width('100%')
    .padding(24)
    .justifyContent(FlexAlign.Center)
  }

  @Builder
  listEmptyBox() {
    Column({ space: 8 }) {
      Text(this.conflictError.length > 0 ? '未能加载冲突列表' : '暂无同步冲突')
        .fontSize(15)
        .fontWeight(FontWeight.Medium)
        .fontColor(this.conflictError.length > 0 ? Theme.ERROR : Theme.TEXT_PRIMARY)
      Text(this.conflictError.length > 0
        ? '当前没有可展示的冲突数据（未显示任何伪造内容），请检查配置与网络后重试。'
        : (this.appliedCaseId.length > 0
          ? `案件 ${this.appliedCaseId} 下未返回同步冲突，可清除筛选查看全部。`
          : '犀照返回的冲突列表为空，说明当前没有待处理的跨端同步冲突。'))
        .fontSize(11)
        .fontColor(Theme.TEXT_SECONDARY)
        .width('100%')
        .textAlign(TextAlign.Center)
        .maxLines(4)
        .textOverflow({ overflow: TextOverflow.Ellipsis })
      Button('刷新')
        .fontSize(13)
        .fontWeight(FontWeight.Medium)
        .fontColor('#FFFFFF')
        .backgroundColor(Theme.QUANTUM_BLUE)
        .borderRadius(12)
        .height(38)
        .enabled(!this.listBusy)
        .onClick((): void => {
          this.reloadConflicts();
        })
    }
    .width('100%')
    .padding(24)
    .justifyContent(FlexAlign.Center)
  }

  build() {
    Column({ space: 8 }) {
      this.topBar()

      Refresh({ refreshing: $$this.isRefreshing }) {
        List({ space: 8, scroller: this.scroller }) {
          ListItem() {
            this.healthCard()
          }

          ListItem() {
            this.conflictHeader()
          }

          ListItem() {
            this.filterPanel()
          }

          if (this.resolveNotice.length > 0) {
            ListItem() {
              this.noticeBanner()
            }
          }

          if (this.conflictError.length > 0) {
            ListItem() {
              this.conflictErrorBox()
            }
          }

          if (this.conflictLoading && this.conflicts.length === 0) {
            ListItem() {
              this.listLoadingBox()
            }
          } else if (this.conflicts.length === 0 && !this.listBusy) {
            ListItem() {
              this.listEmptyBox()
            }
          } else {
            ForEach(this.conflicts, (c: SyncConflict, index: number) => {
              ListItem() {
                this.conflictCard(c, index)
              }
            }, (c: SyncConflict, index: number): string => `${c.id}_${index}_${c.status}_${c.title.length}`)

            ListItem() {
              Text(this.footerText())
                .fontSize(10)
                .fontColor(Theme.TEXT_TERTIARY)
                .width('100%')
                .textAlign(TextAlign.Center)
                .padding({ top: 4, bottom: 12 })
            }
          }
        }
        .width('100%')
        .height('100%')
        .scrollBar(BarState.Auto)
        .edgeEffect(EdgeEffect.Spring)
        .padding({ bottom: 8 })
      }
      .layoutWeight(1)
      .width('100%')
      .onRefreshing((): void => {
        this.onPullRefresh();
      })
    }
    .width('100%')
    .height('100%')
    .padding({ left: 12, right: 12, top: 8, bottom: 8 })
    .backgroundColor(Theme.BG_DEEP)
    .expandSafeArea([SafeAreaType.SYSTEM], [SafeAreaEdge.TOP, SafeAreaEdge.BOTTOM])
  }
}
