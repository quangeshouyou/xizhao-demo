// 案件速查与离线缓存：
// 1) 列表：复用现有 AgentClient.fetchCases（GET /cases?limit=20，带 X-Sync-Token，按项目配置的犀照基地址）；
// 2) 详情：GET /case/overview?case_id= 解析案件基础信息 / 计数 / 证据列表 / 时间线，
//    并补充 POST /data/action（deadline.list）与 GET /agent/todos?case_id= 的真实待办；
// 3) 离线缓存：列表与最近查看的详情持久化到 preferences，刷新失败/无网时展示最近成功数据（标注更新时间），
//    从未成功缓存时只显示真实错误与重试按钮，绝不伪造案件数据。
// 页面由 Index 以全屏浮层方式打开（与 FieldNotesPage / AccessibilityPage 相同），无语音功能。
import { common } from '@kit.AbilityKit';
import { preferences } from '@kit.ArkData';
import { http } from '@kit.NetworkKit';
import { promptAction } from '@kit.ArkUI';
import { Theme } from '../theme/Theme';
import { agentRepo } from '../agent/AgentRepository';
import { agentClient } from '../agent/AgentClient';
import {
  AGENT_TOKEN_REQUIRED_CODE,
  AGENT_TOKEN_REQUIRED_MESSAGE,
  AgentCase,
  AgentConfig,
  AgentError,
  AgentTodo,
  agentBackendMessage,
  agentErrorMessage,
  agentFirstString,
  agentFormatDateTime,
  agentHttpMessage,
  agentTodoPriorityLabel,
  agentTodoStatusLabel
} from '../agent/AgentTypes';

const STORE_NAME: string = 'case_quicklook_cache';
const KEY_LIST_CACHE: string = 'list_cache';
const KEY_DETAIL_CACHE: string = 'detail_cache';
const MAX_DETAIL_CACHE: number = 12;
const MAX_EVIDENCE_SHOW: number = 10;
const MAX_DEADLINE_SHOW: number = 10;
const MAX_EVENT_SHOW: number = 10;

/** 列表中的案件摘要（/cases 真实字段） */
interface QuickCase {
  id: string;
  caseNo: string;
  title: string;
  status: string;
}

/** /case/overview 中的一条证据 */
interface QuickEvidence {
  id: string;
  code: string;
  type: string;
  status: string;
  description: string;
  collectedAt: string;
}

/** deadline.list 中的一条期限 */
interface QuickDeadline {
  id: string;
  nodeType: string;
  dueAt: string;
  status: string;
  legalBasis: string;
}

/** /case/overview 中的一条时间线事件 */
interface QuickEvent {
  seq: number;
  actor: string;
  kind: string;
  detail: string;
  at: string;
}

/** 待办精简展示项 */
interface QuickTodoItem {
  id: string;
  title: string;
  status: string;
  agent: string;
  priority: number;
}

/** 案件详情（真实响应解析结果，同时作为详情缓存结构） */
interface QuickDetail {
  caseId: string;
  caseNo: string;
  title: string;
  status: string;
  caseType: string;
  severity: string;
  owner: string;
  summary: string;
  occurredAt: string;
  createdAt: string;
  updatedAt: string;
  evidenceCount: number;
  documentCount: number;
  deadlineCount: number;
  personCount: number;
  annotationCount: number;
  evidences: QuickEvidence[];
  deadlines: QuickDeadline[];
  events: QuickEvent[];
  todos: QuickTodoItem[];
  deadlinesError: string;
  todosError: string;
  fetchedAt: number;
}

/** 列表离线缓存快照 */
interface ListCache {
  updatedAt: number;
  baseUrl: string;
  cases: QuickCase[];
}

interface RawHttpResult {
  code: number;
  text: string;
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

/** 时间戳 -> YYYY-MM-DD HH:mm */
function formatTs(ts: number): string {
  if (ts <= 0) {
    return '—';
  }
  const d: Date = new Date(ts);
  return `${d.getFullYear()}-${pad2(d.getMonth() + 1)}-${pad2(d.getDate())} ${pad2(d.getHours())}:${pad2(d.getMinutes())}`;
}

/** 时间戳 -> MM-DD HH:mm */
function formatShortTs(ts: number): string {
  if (ts <= 0) {
    return '—';
  }
  const d: Date = new Date(ts);
  return `${pad2(d.getMonth() + 1)}-${pad2(d.getDate())} ${pad2(d.getHours())}:${pad2(d.getMinutes())}`;
}

/** 后端时间字段 -> 可读文本（解析失败原样截断） */
function formatRawTime(raw: string): string {
  const t: string = raw.trim();
  if (t.length === 0) {
    return '—';
  }
  const f: string = agentFormatDateTime(t);
  return f.length > 0 ? f : t;
}

function readNum(rec: Record<string, Object>, keys: string[], fallback: number): number {
  for (const k of keys) {
    const v: Object = rec[k];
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

/** 解析 /case/overview 响应（兼容嵌套 case/counts 与顶层摊平字段） */
function parseOverview(text: string, fallback: QuickCase): QuickDetail {
  let obj: Record<string, Object>;
  try {
    obj = JSON.parse(text) as Record<string, Object>;
  } catch (e) {
    throw new AgentError('AGENT_BAD_RESPONSE', '案件概览接口返回了无法解析的 JSON');
  }
  if (obj === null || typeof obj !== 'object') {
    throw new AgentError('AGENT_BAD_RESPONSE', '案件概览接口返回格式异常');
  }
  if (obj['ok'] === false) {
    const m: string = agentBackendMessage(text);
    throw new AgentError('AGENT_OVERVIEW_REJECTED', m.length > 0 ? m : '案件概览接口返回失败');
  }
  let base: Record<string, Object> = obj;
  const nested: Object = obj['case'];
  if (typeof nested === 'object' && nested !== null && !Array.isArray(nested)) {
    base = nested as Record<string, Object>;
  }
  let countsRec: Record<string, Object> | null = null;
  const countsObj: Object = obj['counts'];
  if (typeof countsObj === 'object' && countsObj !== null && !Array.isArray(countsObj)) {
    countsRec = countsObj as Record<string, Object>;
  }

  const pick = (keys: string[]): string => {
    let s: string = agentFirstString(base, keys);
    if (s.length === 0) {
      s = agentFirstString(obj, keys);
    }
    return s;
  };
  const caseNo: string = pick(['case_no', 'caseNo', 'no']).length > 0
    ? pick(['case_no', 'caseNo', 'no']) : fallback.caseNo;
  const title: string = pick(['title', 'name']).length > 0 ? pick(['title', 'name']) : fallback.title;
  const status: string = pick(['status', 'state']).length > 0 ? pick(['status', 'state']) : fallback.status;
  const caseId: string = pick(['id', 'case_id', 'caseId']).length > 0
    ? pick(['id', 'case_id', 'caseId']) : fallback.id;

  const evidences: QuickEvidence[] = [];
  let rawEv: Object = obj['evidences'];
  if (!Array.isArray(rawEv)) {
    rawEv = obj['evidence'];
  }
  if (!Array.isArray(rawEv)) {
    rawEv = obj['items'];
  }
  if (Array.isArray(rawEv)) {
    const arr: Object[] = rawEv as Object[];
    for (const item of arr) {
      if (typeof item !== 'object' || item === null) {
        continue;
      }
      const rec: Record<string, Object> = item as Record<string, Object>;
      const ev: QuickEvidence = {
        id: agentFirstString(rec, ['id', 'evidence_id', 'evidenceId']),
        code: agentFirstString(rec, ['code', 'evidence_no', 'label', 'title', 'name']),
        type: agentFirstString(rec, ['type', 'kind', 'category']),
        status: agentFirstString(rec, ['status', 'state']),
        description: agentFirstString(rec, ['description', 'summary', 'note', 'content']),
        collectedAt: agentFirstString(rec, ['collected_at', 'collectedAt', 'created_at', 'time'])
      };
      if (ev.id.length === 0 && ev.code.length === 0 && ev.description.length === 0) {
        continue;
      }
      evidences.push(ev);
    }
  }

  const events: QuickEvent[] = [];
  const rawEvents: Object = obj['events'];
  if (Array.isArray(rawEvents)) {
    const arr: Object[] = rawEvents as Object[];
    for (const item of arr) {
      if (typeof item !== 'object' || item === null) {
        continue;
      }
      const rec: Record<string, Object> = item as Record<string, Object>;
      const ev: QuickEvent = {
        seq: readNum(rec, ['seq', 'index'], events.length + 1),
        actor: agentFirstString(rec, ['actor', 'operator', 'owner']),
        kind: agentFirstString(rec, ['kind', 'type', 'action']),
        detail: agentFirstString(rec, ['detail', 'summary', 'text', 'content', 'message']),
        at: agentFirstString(rec, ['at', 'created_at', 'time', 'ts'])
      };
      if (ev.kind.length === 0 && ev.detail.length === 0) {
        continue;
      }
      events.push(ev);
    }
  }

  let evidenceCount: number = readNum(obj, ['evidence_count'], -1);
  let documentCount: number = readNum(obj, ['document_count'], -1);
  let deadlineCount: number = readNum(obj, ['deadline_count'], -1);
  let personCount: number = readNum(obj, ['person_count'], -1);
  if (countsRec !== null) {
    const c: Record<string, Object> = countsRec;
    const e: number = readNum(c, ['evidence', 'evidence_count'], -1);
    if (e >= 0) {
      evidenceCount = e;
    }
    const d: number = readNum(c, ['documents', 'document_count'], -1);
    if (d >= 0) {
      documentCount = d;
    }
    const dl: number = readNum(c, ['deadlines', 'deadline_count'], -1);
    if (dl >= 0) {
      deadlineCount = dl;
    }
    const p: number = readNum(c, ['persons', 'person_count'], -1);
    if (p >= 0) {
      personCount = p;
    }
  }
  if (evidenceCount < 0) {
    evidenceCount = evidences.length;
  }
  const annotationCount: number = readNum(obj, ['annotation_count'], -1);

  const detail: QuickDetail = {
    caseId: caseId,
    caseNo: caseNo,
    title: title,
    status: status,
    caseType: pick(['type', 'case_type', 'caseType']),
    severity: pick(['severity', 'level']),
    owner: pick(['owner', 'assignee', 'handler']),
    summary: pick(['summary', 'description']),
    occurredAt: pick(['occurred_at', 'occurredAt']),
    createdAt: pick(['created_at', 'createdAt']),
    updatedAt: pick(['updated_at', 'updatedAt']),
    evidenceCount: evidenceCount,
    documentCount: documentCount,
    deadlineCount: deadlineCount,
    personCount: personCount,
    annotationCount: annotationCount,
    evidences: evidences,
    deadlines: [],
    events: events,
    todos: [],
    deadlinesError: '',
    todosError: '',
    fetchedAt: Date.now()
  };
  return detail;
}

/** 解析 POST /data/action（deadline.list）响应 */
function parseDeadlines(text: string): QuickDeadline[] {
  let obj: Record<string, Object>;
  try {
    obj = JSON.parse(text) as Record<string, Object>;
  } catch (e) {
    throw new AgentError('DEADLINE_BAD_RESPONSE', '期限列表接口返回了无法解析的 JSON');
  }
  if (obj['ok'] === false) {
    const m: string = agentBackendMessage(text);
    throw new AgentError('DEADLINE_LIST_REJECTED', m.length > 0 ? m : '期限列表接口返回失败');
  }
  let raw: Object = obj['deadlines'];
  if (!Array.isArray(raw)) {
    raw = obj['items'];
  }
  const out: QuickDeadline[] = [];
  if (!Array.isArray(raw)) {
    return out;
  }
  const arr: Object[] = raw as Object[];
  for (const item of arr) {
    if (typeof item !== 'object' || item === null) {
      continue;
    }
    const rec: Record<string, Object> = item as Record<string, Object>;
    const dl: QuickDeadline = {
      id: agentFirstString(rec, ['id', 'deadline_id']),
      nodeType: agentFirstString(rec, ['node_type', 'nodeType', 'type', 'name', 'title']),
      dueAt: agentFirstString(rec, ['due_at', 'dueAt', 'deadline_at', 'deadlineAt', 'at', 'time']),
      status: agentFirstString(rec, ['status', 'state']),
      legalBasis: agentFirstString(rec, ['legal_basis', 'legalBasis', 'basis', 'law'])
    };
    if (dl.nodeType.length === 0 && dl.dueAt.length === 0) {
      continue;
    }
    out.push(dl);
  }
  return out;
}

/** 带鉴权的 GET（与 AgentClient 相同约定：除 /ping 外要求 X-Sync-Token） */
async function rawGet(cfg: AgentConfig, pathWithQuery: string, connectMs: number,
  readMs: number): Promise<RawHttpResult> {
  const base: string = trimSlash(cfg.baseUrl.trim());
  if (base.length === 0) {
    throw new AgentError('AGENT_NOT_CONFIGURED', '未配置桌面犀照 Agent：请先在「更多 → 设置 → 同步与令牌」填写基础地址并保存');
  }
  const token: string = cfg.token.trim();
  if (token.length === 0) {
    throw new AgentError(AGENT_TOKEN_REQUIRED_CODE, AGENT_TOKEN_REQUIRED_MESSAGE);
  }
  const header: Record<string, string> = {
    'Accept': 'application/json',
    'X-Sync-Token': token
  };
  const req: http.HttpRequest = http.createHttp();
  try {
    const res: http.HttpResponse = await req.request(`${base}${pathWithQuery}`, {
      method: http.RequestMethod.GET,
      header: header,
      expectDataType: http.HttpDataType.STRING,
      connectTimeout: connectMs,
      readTimeout: readMs
    });
    const text: string = typeof res.result === 'string' ? res.result as string : '';
    return { code: res.responseCode, text: text };
  } catch (e) {
    throw new AgentError('AGENT_NETWORK',
      `网络请求失败：${agentErrorMessage(e)}。请检查网络连接、基础地址与证书。`);
  } finally {
    req.destroy();
  }
}

/** 带鉴权的 POST /data/action */
async function postDataAction(cfg: AgentConfig, actionName: string, args: Record<string, Object>,
  connectMs: number, readMs: number): Promise<RawHttpResult> {
  const base: string = trimSlash(cfg.baseUrl.trim());
  if (base.length === 0) {
    throw new AgentError('AGENT_NOT_CONFIGURED', '未配置桌面犀照 Agent：请先填写基础地址并保存');
  }
  const token: string = cfg.token.trim();
  if (token.length === 0) {
    throw new AgentError(AGENT_TOKEN_REQUIRED_CODE, AGENT_TOKEN_REQUIRED_MESSAGE);
  }
  const header: Record<string, string> = {
    'Content-Type': 'application/json',
    'Accept': 'application/json',
    'X-Sync-Token': token
  };
  const body: Record<string, Object> = {};
  body['name'] = actionName;
  body['args'] = args;
  const req: http.HttpRequest = http.createHttp();
  try {
    const res: http.HttpResponse = await req.request(`${base}/data/action`, {
      method: http.RequestMethod.POST,
      header: header,
      extraData: JSON.stringify(body),
      expectDataType: http.HttpDataType.STRING,
      connectTimeout: connectMs,
      readTimeout: readMs
    });
    const text: string = typeof res.result === 'string' ? res.result as string : '';
    return { code: res.responseCode, text: text };
  } catch (e) {
    throw new AgentError('AGENT_NETWORK',
      `网络请求失败：${agentErrorMessage(e)}。请检查网络连接、基础地址与证书。`);
  } finally {
    req.destroy();
  }
}

@Component
export struct CaseQuickLookPage {
  /** 关闭回调：由 Index 浮层传入（返回首页） */
  onClose: () => void = (): void => {};

  // 列表状态
  @State private cases: QuickCase[] = [];
  @State private keyword: string = '';
  @State private loadingList: boolean = false;
  @State private listBusy: boolean = false;
  @State private isRefreshing: boolean = false;
  @State private online: boolean = false;
  @State private listFromCache: boolean = false;
  @State private cacheAt: number = 0;
  @State private listError: string = '';
  @State private cfgBase: string = '';
  @State private cfgTokenSet: boolean = false;
  @State private timeMap: Record<string, string> = {};

  // 详情状态
  @State private detailOpen: boolean = false;
  @State private detailCaseId: string = '';
  @State private detailCaseNo: string = '';
  @State private detailTitle: string = '';
  @State private detail: QuickDetail | null = null;
  @State private detailLoading: boolean = false;
  @State private detailFromCache: boolean = false;
  @State private detailError: string = '';

  private store: preferences.Preferences | null = null;
  private storeReady: boolean = false;
  private disposed: boolean = false;
  private listGen: number = 0;
  private detailGen: number = 0;
  private detailCache: QuickDetail[] = [];
  private listScroller: Scroller = new Scroller();
  private detailScroller: Scroller = new Scroller();
  private currentCaseId: string = '';

  aboutToAppear(): void {
    this.disposed = false;
    void this.initPage();
  }

  aboutToDisappear(): void {
    this.disposed = true;
    this.listGen++;
    this.detailGen++;
    // 在途请求已被代际号作废，复位忙碌标志（避免同实例再次显示时按钮永久不可用）
    this.listBusy = false;
    this.loadingList = false;
    this.detailLoading = false;
    this.isRefreshing = false;
  }

  /* ================= 初始化与缓存 ================= */

  private async ensureStore(): Promise<boolean> {
    if (this.storeReady && this.store !== null) {
      return true;
    }
    try {
      const ctx: common.UIAbilityContext = getContext(this) as common.UIAbilityContext;
      this.store = await preferences.getPreferences(ctx, STORE_NAME);
      this.storeReady = this.store !== null;
      return this.storeReady;
    } catch (e) {
      console.error(`[CaseQuickLook] open store failed: ${JSON.stringify(e)}`);
      return false;
    }
  }

  private async loadListCache(): Promise<ListCache | null> {
    const ready: boolean = await this.ensureStore();
    if (!ready || this.store === null) {
      return null;
    }
    try {
      const json: string = await this.store.get(KEY_LIST_CACHE, '') as string;
      if (json.length === 0) {
        return null;
      }
      const parsed: ListCache = JSON.parse(json) as ListCache;
      if (parsed === null || !Array.isArray(parsed.cases)) {
        return null;
      }
      const cases: QuickCase[] = [];
      for (const c of parsed.cases) {
        if (c !== null && c.id !== undefined && c.id.length > 0) {
          cases.push({ id: c.id, caseNo: c.caseNo ?? '', title: c.title ?? '', status: c.status ?? '' });
        }
      }
      return {
        updatedAt: typeof parsed.updatedAt === 'number' ? parsed.updatedAt : 0,
        baseUrl: parsed.baseUrl ?? '',
        cases: cases
      };
    } catch (e) {
      console.error(`[CaseQuickLook] load list cache failed: ${JSON.stringify(e)}`);
      return null;
    }
  }

  private async saveListCache(list: QuickCase[], updatedAt: number, baseUrl: string): Promise<void> {
    const ready: boolean = await this.ensureStore();
    if (!ready || this.store === null) {
      return;
    }
    try {
      const snap: ListCache = { updatedAt: updatedAt, baseUrl: baseUrl, cases: list };
      await this.store.put(KEY_LIST_CACHE, JSON.stringify(snap));
      await this.store.flush();
    } catch (e) {
      console.error(`[CaseQuickLook] save list cache failed: ${JSON.stringify(e)}`);
    }
  }

  private async loadDetailCache(): Promise<void> {
    const ready: boolean = await this.ensureStore();
    if (!ready || this.store === null) {
      return;
    }
    try {
      const json: string = await this.store.get(KEY_DETAIL_CACHE, '[]') as string;
      if (json.length === 0) {
        return;
      }
      const arr: QuickDetail[] = JSON.parse(json) as QuickDetail[];
      if (Array.isArray(arr)) {
        const list: QuickDetail[] = [];
        for (const d of arr) {
          if (d !== null && d.caseId !== undefined && d.caseId.length > 0 &&
            Array.isArray(d.evidences) && Array.isArray(d.deadlines) &&
            Array.isArray(d.events) && Array.isArray(d.todos)) {
            list.push(d);
          }
        }
        list.sort((a: QuickDetail, b: QuickDetail): number => b.fetchedAt - a.fetchedAt);
        this.detailCache = list.slice(0, MAX_DETAIL_CACHE);
        this.rebuildTimeMap();
      }
    } catch (e) {
      console.error(`[CaseQuickLook] load detail cache failed: ${JSON.stringify(e)}`);
      this.detailCache = [];
    }
  }

  private async saveDetailCache(d: QuickDetail): Promise<void> {
    const kept: QuickDetail[] = [];
    for (const item of this.detailCache) {
      if (item.caseId !== d.caseId) {
        kept.push(item);
      }
    }
    kept.unshift(d);
    this.detailCache = kept.slice(0, MAX_DETAIL_CACHE);
    this.rebuildTimeMap();
    const ready: boolean = await this.ensureStore();
    if (!ready || this.store === null) {
      return;
    }
    try {
      await this.store.put(KEY_DETAIL_CACHE, JSON.stringify(this.detailCache));
      await this.store.flush();
    } catch (e) {
      console.error(`[CaseQuickLook] save detail cache failed: ${JSON.stringify(e)}`);
    }
  }

  private rebuildTimeMap(): void {
    const tm: Record<string, string> = {};
    for (const d of this.detailCache) {
      const t: string = d.createdAt.length > 0 ? d.createdAt : d.occurredAt;
      if (t.length > 0) {
        tm[d.caseId] = t;
      }
    }
    this.timeMap = tm;
  }

  private findCachedDetail(caseId: string): QuickDetail | null {
    for (const d of this.detailCache) {
      if (d.caseId === caseId) {
        return d;
      }
    }
    return null;
  }

  private async initPage(): Promise<void> {
    const ctx: common.UIAbilityContext = getContext(this) as common.UIAbilityContext;
    try {
      await agentRepo.ensureInit(ctx);
    } catch (e) {
      console.error(`[CaseQuickLook] agentRepo init: ${JSON.stringify(e)}`);
    }
    await this.ensureStore();
    await this.loadDetailCache();
    await this.loadListCache().then((cached: ListCache | null): void => {
      if (cached !== null && cached.cases.length > 0 && !this.disposed) {
        this.cases = cached.cases;
        this.cacheAt = cached.updatedAt;
        this.listFromCache = true;
        this.loadingList = false;
      }
    });
    if (this.disposed) {
      return;
    }
    const cfg: AgentConfig = agentRepo.getConfig();
    this.cfgBase = cfg.baseUrl.trim();
    this.cfgTokenSet = cfg.token.trim().length > 0;
    if (this.cfgBase.length === 0) {
      this.online = false;
      this.listFromCache = this.cases.length > 0;
      this.listError = '未配置犀照基础地址：请在「更多 → 设置 → 同步与令牌」填写并保存后重试';
      return;
    }
    void this.loadList(false);
  }

  /* ================= 列表加载与离线回退 ================= */

  private async loadList(manual: boolean): Promise<void> {
    if (this.listBusy) {
      this.isRefreshing = false;
      return;
    }
    this.listBusy = true;
    this.listGen++;
    const gen: number = this.listGen;
    this.listError = '';
    const cfg: AgentConfig = agentRepo.getConfig();
    this.cfgBase = cfg.baseUrl.trim();
    this.cfgTokenSet = cfg.token.trim().length > 0;
    if (this.cases.length === 0) {
      this.loadingList = true;
    }
    try {
      if (this.cfgBase.length === 0) {
        throw new AgentError('AGENT_NOT_CONFIGURED',
          '未配置桌面犀照 Agent：请先在「更多 → 设置 → 同步与令牌」填写基础地址并保存');
      }
      const list: AgentCase[] = await agentClient.fetchCases(cfg);
      if (this.disposed || gen !== this.listGen) {
        return;
      }
      const out: QuickCase[] = [];
      for (const c of list) {
        out.push({ id: c.id, caseNo: c.caseNo, title: c.title, status: c.status });
      }
      const now: number = Date.now();
      this.cases = out;
      this.online = true;
      this.listFromCache = false;
      this.cacheAt = now;
      this.listError = '';
      await this.saveListCache(out, now, this.cfgBase);
      if (manual && !this.disposed) {
        promptAction.showToast({ message: `已刷新：${out.length} 件案件` });
      }
    } catch (e) {
      if (this.disposed || gen !== this.listGen) {
        return;
      }
      const msg: string = agentErrorMessage(e);
      this.online = false;
      this.listError = msg;
      if (this.cases.length > 0 && this.cacheAt > 0) {
        // 已有上次成功数据或缓存：继续展示并标注离线缓存
        this.listFromCache = true;
        if (manual) {
          promptAction.showToast({ message: '刷新失败，继续显示离线缓存' });
        }
      } else {
        const cached: ListCache | null = await this.loadListCache();
        if (this.disposed || gen !== this.listGen) {
          return;
        }
        if (cached !== null && cached.cases.length > 0) {
          this.cases = cached.cases;
          this.cacheAt = cached.updatedAt;
          this.listFromCache = true;
          if (manual) {
            promptAction.showToast({ message: '刷新失败，已载入离线缓存' });
          }
        } else {
          this.cases = [];
          this.cacheAt = 0;
          this.listFromCache = false;
        }
      }
    } finally {
      if (gen === this.listGen && !this.disposed) {
        this.listBusy = false;
        this.loadingList = false;
        this.isRefreshing = false;
      }
    }
  }

  private retryList(): void {
    if (this.listBusy) {
      return;
    }
    void this.loadList(true);
  }

  private filteredCases(): QuickCase[] {
    const kw: string = this.keyword.trim().toLowerCase();
    if (kw.length === 0) {
      return this.cases;
    }
    const out: QuickCase[] = [];
    for (const c of this.cases) {
      const hay: string = `${c.caseNo} ${c.title} ${c.status} ${c.id}`.toLowerCase();
      if (hay.indexOf(kw) >= 0) {
        out.push(c);
      }
    }
    return out;
  }

  /* ================= 详情加载与离线回退 ================= */

  private openCase(c: QuickCase): void {
    this.detailGen++;
    this.detailOpen = true;
    this.detailCaseId = c.id;
    this.detailCaseNo = c.caseNo;
    this.detailTitle = c.title.length > 0 ? c.title : (c.caseNo.length > 0 ? c.caseNo : c.id);
    this.currentCaseId = c.id;
    this.detailError = '';
    this.detailFromCache = false;
    const cached: QuickDetail | null = this.findCachedDetail(c.id);
    if (cached !== null) {
      this.detail = cached;
      this.detailFromCache = true;
    } else {
      this.detail = null;
    }
    void this.loadDetail(c);
  }

  private closeDetail(): void {
    this.detailGen++;
    this.detailOpen = false;
    this.detailLoading = false;
    this.currentCaseId = '';
  }

  private reloadDetail(): void {
    if (this.detailLoading) {
      return;
    }
    const c: QuickCase = {
      id: this.detailCaseId,
      caseNo: this.detailCaseNo,
      title: this.detailTitle,
      status: this.detail !== null ? (this.detail as QuickDetail).status : ''
    };
    void this.loadDetail(c);
  }

  private async loadDetail(c: QuickCase): Promise<void> {
    this.detailGen++;
    const gen: number = this.detailGen;
    this.detailLoading = true;
    this.detailError = '';
    const cfg: AgentConfig = agentRepo.getConfig();
    this.cfgBase = cfg.baseUrl.trim();
    this.cfgTokenSet = cfg.token.trim().length > 0;
    try {
      if (this.cfgBase.length === 0) {
        throw new AgentError('AGENT_NOT_CONFIGURED',
          '未配置桌面犀照 Agent：请先在「更多 → 设置 → 同步与令牌」填写基础地址并保存');
      }
      const path: string = `/case/overview?case_id=${encodeURIComponent(c.id)}`;
      const res: RawHttpResult = await rawGet(cfg, path, 8000, 20000);
      if (res.code !== 200) {
        throw new AgentError(`AGENT_HTTP_${res.code}`,
          agentHttpMessage(res.code, agentBackendMessage(res.text)));
      }
      const parsed: QuickDetail = parseOverview(res.text, c);

      // 期限明细（data action deadline.list），失败只影响该分区，不伪造
      let deadlines: QuickDeadline[] = [];
      let deadlinesError: string = '';
      try {
        const args: Record<string, Object> = {};
        args['case_id'] = c.id;
        const dr: RawHttpResult = await postDataAction(cfg, 'deadline.list', args, 8000, 15000);
        if (dr.code === 200) {
          deadlines = parseDeadlines(dr.text);
        } else {
          deadlinesError = agentHttpMessage(dr.code, agentBackendMessage(dr.text));
        }
      } catch (e2) {
        deadlinesError = agentErrorMessage(e2);
      }

      // 待办清单（已有 AgentClient 方法）
      let todos: QuickTodoItem[] = [];
      let todosError: string = '';
      try {
        const tl: AgentTodo[] = await agentClient.fetchTodos(cfg, c.id, '', 20);
        for (const t of tl) {
          todos.push({
            id: t.id,
            title: t.title,
            status: t.status,
            agent: t.agent,
            priority: t.priority
          });
        }
      } catch (e3) {
        todosError = agentErrorMessage(e3);
      }

      if (this.disposed || gen !== this.detailGen) {
        return;
      }
      parsed.deadlines = deadlines;
      parsed.deadlinesError = deadlinesError;
      parsed.todos = todos;
      parsed.todosError = todosError;
      parsed.fetchedAt = Date.now();
      this.detail = parsed;
      this.detailFromCache = false;
      this.detailError = '';
      await this.saveDetailCache(parsed);
    } catch (e) {
      if (this.disposed || gen !== this.detailGen) {
        return;
      }
      const msg: string = agentErrorMessage(e);
      this.detailError = msg;
      const cached: QuickDetail | null = this.findCachedDetail(c.id);
      if (cached !== null) {
        this.detail = cached;
        this.detailFromCache = true;
      }
    } finally {
      if (gen === this.detailGen && !this.disposed) {
        this.detailLoading = false;
      }
    }
  }

  /* ================= 展示辅助 ================= */

  private statusDotColor(): string {
    if (this.cases.length > 0 && !this.online) {
      return this.listFromCache ? Theme.WARNING : Theme.ERROR;
    }
    if (this.online) {
      return Theme.SUCCESS;
    }
    if (this.cfgBase.length === 0) {
      return Theme.WARNING;
    }
    if (this.listError.length > 0) {
      return Theme.ERROR;
    }
    return Theme.TEXT_TERTIARY;
  }

  private statusMain(): string {
    if (this.loadingList && this.cases.length === 0) {
      return '正在加载案件…';
    }
    if (this.listBusy) {
      return '正在联网刷新…';
    }
    if (this.online) {
      return `在线 · 已更新 ${formatTs(this.cacheAt)}`;
    }
    if (this.cases.length > 0 && this.listFromCache) {
      return `离线缓存 · 更新于 ${formatTs(this.cacheAt)}`;
    }
    if (this.cfgBase.length === 0) {
      return '未配置犀照';
    }
    if (this.listError.length > 0) {
      return '加载失败（无本地缓存）';
    }
    return '待加载';
  }

  private statusDetail(): string {
    if (this.cfgBase.length === 0) {
      return this.cases.length > 0
        ? `当前显示离线缓存（${formatTs(this.cacheAt)}）`
        : '请在「更多 → 设置 → 同步与令牌」填写犀照基础地址与 X-Sync-Token 后重试。';
    }
    if (this.online) {
      const tokenHint: string = this.cfgTokenSet ? '' : '（未填同步令牌）';
      return `数据源：${this.cfgBase}${tokenHint} · 共 ${this.cases.length} 件`;
    }
    if (this.listError.length > 0) {
      if (this.cases.length > 0) {
        return `当前显示离线缓存 · 刷新失败：${this.listError}`;
      }
      return this.listError;
    }
    return `数据源：${this.cfgBase}`;
  }

  private statusMainColor(): string {
    if (this.online) {
      return Theme.SUCCESS;
    }
    if (this.cases.length > 0 && this.listFromCache) {
      return Theme.WARNING;
    }
    if (this.listError.length > 0) {
      return Theme.ERROR;
    }
    return Theme.TEXT_SECONDARY;
  }

  private statusBadgeFg(status: string): string {
    const s: string = status.trim().toLowerCase();
    if (s.indexOf('结') >= 0 || s.indexOf('完成') >= 0 || s.indexOf('归档') >= 0 ||
      s === 'closed' || s === 'done' || s === 'archived') {
      return Theme.SUCCESS;
    }
    if (s.indexOf('办') >= 0 || s.indexOf('进行') >= 0 || s.indexOf('侦查') >= 0 ||
      s === 'open' || s === 'active' || s === 'investigating') {
      return Theme.QUANTUM_BLUE;
    }
    return Theme.WARNING;
  }

  private statusBadgeBg(status: string): string {
    const fg: string = this.statusBadgeFg(status);
    if (fg === Theme.SUCCESS) {
      return 'rgba(16,185,129,0.12)';
    }
    if (fg === Theme.QUANTUM_BLUE) {
      return 'rgba(47,107,255,0.12)';
    }
    return 'rgba(245,158,11,0.14)';
  }

  private cardTimeText(c: QuickCase): string {
    const t: string = this.timeMap[c.id] || '';
    if (t.length > 0) {
      return `案件时间 ${formatRawTime(t)}`;
    }
    if (this.cacheAt > 0) {
      return `快照 ${formatShortTs(this.cacheAt)}`;
    }
    return '暂无时间';
  }

  private detailTimeText(d: QuickDetail): string {
    return `详情获取于 ${formatTs(d.fetchedAt)}${this.detailFromCache ? ' · 离线缓存' : ''}`;
  }

  private countText(n: number): string {
    return n >= 0 ? `${n}` : '—';
  }

  private evidenceName(ev: QuickEvidence): string {
    if (ev.code.length > 0) {
      return ev.code;
    }
    if (ev.id.length > 0) {
      return `证据 ${ev.id}`;
    }
    if (ev.description.length > 0) {
      return ev.description;
    }
    return '未命名证据';
  }

  /* ================= UI ================= */

  build() {
    Column() {
      if (!this.detailOpen) {
        this.listView()
      } else {
        this.detailView()
      }
    }
    .width('100%')
    .height('100%')
    .backgroundColor(Theme.BG_DEEP)
    .expandSafeArea([SafeAreaType.SYSTEM], [SafeAreaEdge.TOP, SafeAreaEdge.BOTTOM])
  }

  @Builder
  listView() {
    Column({ space: 10 }) {
      // 顶部栏：返回 + 标题 + 刷新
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
          Text('案件速查')
            .fontSize(22)
            .fontWeight(FontWeight.Bold)
            .fontColor(Theme.TEXT_PRIMARY)
          Text('案件列表 · 搜索 · 详情摘要 · 离线缓存')
            .fontSize(10)
            .fontColor(Theme.TEXT_SECONDARY)
            .maxLines(1)
            .textOverflow({ overflow: TextOverflow.Ellipsis })
        }
        .alignItems(HorizontalAlign.Start)
        .layoutWeight(1)
        Button(this.listBusy ? '刷新中…' : '刷新')
          .fontSize(13)
          .fontWeight(FontWeight.Medium)
          .height(34)
          .fontColor('#FFFFFF')
          .backgroundColor(Theme.QUANTUM_BLUE)
          .borderRadius(12)
          .enabled(!this.listBusy)
          .onClick((): void => {
            this.retryList();
          })
      }
      .width('100%')
      .padding({ top: 8 })

      // 状态卡：在线/离线缓存/未配置 + 最后更新时间 + 真实错误
      Column({ space: 5 }) {
        Row({ space: 8 }) {
          Circle({ width: 8, height: 8 })
            .fill(this.statusDotColor())
          Text(this.statusMain())
            .fontSize(12)
            .fontWeight(FontWeight.Medium)
            .fontColor(this.statusMainColor())
            .layoutWeight(1)
            .maxLines(2)
            .textOverflow({ overflow: TextOverflow.Ellipsis })
          if (this.cases.length > 0) {
            Text(`${this.cases.length} 件`)
              .fontSize(11)
              .fontColor(Theme.TEXT_SECONDARY)
          }
        }
        .width('100%')

        if (this.statusDetail().length > 0) {
          Text(this.statusDetail())
            .fontSize(10)
            .fontColor(this.online ? Theme.TEXT_SECONDARY : Theme.TEXT_SECONDARY)
            .width('100%')
            .maxLines(3)
            .textOverflow({ overflow: TextOverflow.Ellipsis })
        }
        if (!this.online && this.listError.length > 0 && this.cases.length === 0) {
          Row({ space: 8 }) {
            Text('重试')
              .fontSize(12)
              .fontWeight(FontWeight.Medium)
              .fontColor(Theme.QUANTUM_BLUE)
              .padding({ left: 12, right: 12, top: 6, bottom: 6 })
              .backgroundColor(Theme.HALO_BLUE)
              .borderRadius(10)
              .onClick((): void => {
                this.retryList();
              })
          }
          .width('100%')
          .justifyContent(FlexAlign.Start)
        }
      }
      .width('100%')
      .padding(10)
      .backgroundColor(Theme.GLASS_STRONG)
      .borderRadius(14)
      .border({ width: 1, color: Theme.GLASS_BORDER })

      // 搜索框（本地过滤：标题/案号/状态/关键词）
      Row({ space: 8 }) {
        TextInput({ placeholder: '搜索标题 / 案号 / 状态 / 关键词', text: this.keyword })
          .fontSize(14)
          .height(40)
          .layoutWeight(1)
          .backgroundColor('#FFFFFF')
          .borderRadius(12)
          .border({ width: 1, color: Theme.GLASS_BORDER })
          .onChange((value: string): void => {
            this.keyword = value;
          })
        if (this.keyword.length > 0) {
          Button('清除')
            .fontSize(12)
            .height(40)
            .fontColor(Theme.TEXT_SECONDARY)
            .backgroundColor('#FFFFFF')
            .border({ width: 1, color: Theme.GLASS_BORDER })
            .borderRadius(12)
            .onClick((): void => {
              this.keyword = '';
            })
        }
      }
      .width('100%')

      if (this.cases.length > 0) {
        Row({ space: 6 }) {
          Text(this.keyword.trim().length > 0
            ? `筛选结果 ${this.filteredCases().length} / ${this.cases.length} 件`
            : `共 ${this.cases.length} 件案件`)
            .fontSize(10)
            .fontColor(Theme.TEXT_TERTIARY)
          Blank()
          Text('下拉或点击「刷新」重新拉取')
            .fontSize(10)
            .fontColor(Theme.TEXT_TERTIARY)
        }
        .width('100%')
      }

      // 主体区域
      if (this.loadingList && this.cases.length === 0) {
        Column({ space: 10 }) {
          LoadingProgress()
            .width(36)
            .height(36)
            .color(Theme.QUANTUM_BLUE)
          Text('正在从犀照拉取案件列表…')
            .fontSize(12)
            .fontColor(Theme.TEXT_SECONDARY)
        }
        .width('100%')
        .layoutWeight(1)
        .justifyContent(FlexAlign.Center)
      } else if (this.cases.length === 0) {
        Column({ space: 10 }) {
          if (this.listError.length > 0) {
            Text('加载失败')
              .fontSize(15)
              .fontWeight(FontWeight.Medium)
              .fontColor(Theme.ERROR)
            Text(this.listError)
              .fontSize(12)
              .fontColor(Theme.TEXT_SECONDARY)
              .width('100%')
              .textAlign(TextAlign.Center)
            Text('当前无本地缓存，未显示任何伪造数据。')
              .fontSize(10)
              .fontColor(Theme.TEXT_TERTIARY)
            Button('重试')
              .fontSize(13)
              .fontWeight(FontWeight.Medium)
              .fontColor('#FFFFFF')
              .backgroundColor(Theme.QUANTUM_BLUE)
              .borderRadius(12)
              .height(38)
              .onClick((): void => {
                this.retryList();
              })
          } else {
            Text('暂无案件')
              .fontSize(15)
              .fontWeight(FontWeight.Medium)
              .fontColor(Theme.TEXT_PRIMARY)
            Text('犀照返回的案件列表为空，可点击刷新重试。')
              .fontSize(12)
              .fontColor(Theme.TEXT_SECONDARY)
            Button('刷新')
              .fontSize(13)
              .fontWeight(FontWeight.Medium)
              .fontColor('#FFFFFF')
              .backgroundColor(Theme.QUANTUM_BLUE)
              .borderRadius(12)
              .height(38)
              .onClick((): void => {
                this.retryList();
              })
          }
        }
        .width('100%')
        .layoutWeight(1)
        .padding(16)
        .justifyContent(FlexAlign.Center)
      } else if (this.filteredCases().length === 0) {
        Column({ space: 8 }) {
          Text(`没有匹配「${this.keyword.trim()}」的案件`)
            .fontSize(14)
            .fontWeight(FontWeight.Medium)
            .fontColor(Theme.TEXT_PRIMARY)
          Text('可清空搜索词查看全部案件。')
            .fontSize(11)
            .fontColor(Theme.TEXT_SECONDARY)
          Button('清空搜索')
            .fontSize(12)
            .fontColor(Theme.QUANTUM_BLUE)
            .backgroundColor(Theme.HALO_BLUE)
            .borderRadius(10)
            .height(34)
            .onClick((): void => {
              this.keyword = '';
            })
        }
        .width('100%')
        .layoutWeight(1)
        .padding(16)
        .justifyContent(FlexAlign.Center)
      } else {
        Refresh({ refreshing: $$this.isRefreshing }) {
          List({ space: 8, scroller: this.listScroller }) {
            ForEach(this.filteredCases(), (c: QuickCase) => {
              ListItem() {
                this.caseCard(c)
              }
            }, (c: QuickCase): string => c.id)
            ListItem() {
              Text(this.keyword.trim().length > 0
                ? `已筛选 ${this.filteredCases().length} 件（共 ${this.cases.length} 件）`
                : `共 ${this.cases.length} 件 · 数据来源：犀照 /cases`)
                .fontSize(10)
                .fontColor(Theme.TEXT_TERTIARY)
                .width('100%')
                .textAlign(TextAlign.Center)
                .padding({ top: 4, bottom: 12 })
            }
          }
          .width('100%')
          .height('100%')
          .scrollBar(BarState.Auto)
          .edgeEffect(EdgeEffect.Spring)
        }
        .layoutWeight(1)
        .width('100%')
        .onRefreshing((): void => {
          if (this.listBusy) {
            this.isRefreshing = false;
            return;
          }
          this.isRefreshing = true;
          void this.loadList(true);
        })
      }
    }
    .width('100%')
    .height('100%')
    .padding({ left: 14, right: 14, top: 10, bottom: 10 })
  }

  @Builder
  caseCard(c: QuickCase) {
    Column({ space: 6 }) {
      Row({ space: 8 }) {
        Text(c.title.length > 0 ? c.title : '（未命名案件）')
          .fontSize(15)
          .fontWeight(FontWeight.Medium)
          .fontColor(Theme.TEXT_PRIMARY)
          .maxLines(2)
          .textOverflow({ overflow: TextOverflow.Ellipsis })
          .layoutWeight(1)
        Text(c.status.length > 0 ? c.status : '状态未知')
          .fontSize(10)
          .fontColor(this.statusBadgeFg(c.status))
          .padding({ left: 7, right: 7, top: 2, bottom: 2 })
          .backgroundColor(this.statusBadgeBg(c.status))
          .borderRadius(8)
          .maxLines(1)
      }
      .width('100%')
      .alignItems(VerticalAlign.Top)

      Row({ space: 6 }) {
        Text(c.caseNo.length > 0 ? `案号 ${c.caseNo}` : `案件 ${c.id}`)
          .fontSize(11)
          .fontColor(Theme.TEXT_SECONDARY)
          .maxLines(1)
          .textOverflow({ overflow: TextOverflow.Ellipsis })
          .layoutWeight(1)
        Text(this.cardTimeText(c))
          .fontSize(10)
          .fontColor(Theme.TEXT_TERTIARY)
          .maxLines(1)
      }
      .width('100%')
    }
    .width('100%')
    .padding(12)
    .backgroundColor('#FFFFFF')
    .borderRadius(14)
    .border({ width: 1, color: Theme.GLASS_BORDER })
    .shadow({ radius: 8, color: 'rgba(15,23,42,0.05)', offsetY: 2 })
    .onClick((): void => {
      this.openCase(c);
    })
  }

  @Builder
  detailView() {
    Column({ space: 10 }) {
      Row({ space: 10 }) {
        Button('返回列表')
          .fontSize(13)
          .height(34)
          .fontColor(Theme.TEXT_PRIMARY)
          .backgroundColor('rgba(255,255,255,0.8)')
          .border({ width: 1, color: Theme.GLASS_BORDER })
          .borderRadius(12)
          .onClick((): void => {
            this.closeDetail();
          })
        Column({ space: 1 }) {
          Text('案件详情')
            .fontSize(20)
            .fontWeight(FontWeight.Bold)
            .fontColor(Theme.TEXT_PRIMARY)
          Text(this.detailCaseNo.length > 0 ? `案号 ${this.detailCaseNo}` : `案件 ${this.detailCaseId}`)
            .fontSize(10)
            .fontColor(Theme.TEXT_SECONDARY)
            .maxLines(1)
            .textOverflow({ overflow: TextOverflow.Ellipsis })
        }
        .alignItems(HorizontalAlign.Start)
        .layoutWeight(1)
        Button(this.detailLoading ? '加载中…' : '刷新详情')
          .fontSize(12)
          .fontWeight(FontWeight.Medium)
          .height(34)
          .fontColor('#FFFFFF')
          .backgroundColor(Theme.QUANTUM_BLUE)
          .borderRadius(12)
          .enabled(!this.detailLoading)
          .onClick((): void => {
            this.reloadDetail();
          })
      }
      .width('100%')
      .padding({ top: 8 })

      Scroll(this.detailScroller) {
        Column({ space: 10 }) {
          if (this.detailError.length > 0) {
            Column({ space: 6 }) {
              Text(this.detail !== null && this.detailFromCache
                ? `详情刷新失败，当前显示离线缓存：${this.detailError}`
                : `详情加载失败：${this.detailError}`)
                .fontSize(11)
                .fontColor(Theme.ERROR)
                .width('100%')
              Row({ space: 8 }) {
                Text('重试')
                  .fontSize(12)
                  .fontWeight(FontWeight.Medium)
                  .fontColor(Theme.QUANTUM_BLUE)
                  .padding({ left: 12, right: 12, top: 6, bottom: 6 })
                  .backgroundColor(Theme.HALO_BLUE)
                  .borderRadius(10)
                  .onClick((): void => {
                    this.reloadDetail();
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

          if (this.detailLoading && this.detail === null) {
            Column({ space: 10 }) {
              LoadingProgress()
                .width(34)
                .height(34)
                .color(Theme.QUANTUM_BLUE)
              Text('正在加载案件详情摘要…')
                .fontSize(12)
                .fontColor(Theme.TEXT_SECONDARY)
            }
            .width('100%')
            .padding(24)
          } else if (this.detail !== null) {
            this.detailContent(this.detail as QuickDetail)
          } else if (!this.detailLoading) {
            Column({ space: 8 }) {
              Text('未能加载案件详情')
                .fontSize(14)
                .fontWeight(FontWeight.Medium)
                .fontColor(Theme.TEXT_PRIMARY)
              Text('该案件暂无离线详情缓存，请检查网络与犀照配置后重试。')
                .fontSize(11)
                .fontColor(Theme.TEXT_SECONDARY)
                .textAlign(TextAlign.Center)
              Button('重试')
                .fontSize(13)
                .fontWeight(FontWeight.Medium)
                .fontColor('#FFFFFF')
                .backgroundColor(Theme.QUANTUM_BLUE)
                .borderRadius(12)
                .height(38)
                .onClick((): void => {
                  this.reloadDetail();
                })
            }
            .width('100%')
            .padding(24)
            .justifyContent(FlexAlign.Center)
          }

          if (this.detailLoading && this.detail !== null) {
            Text('正在刷新详情（当前显示缓存）…')
              .fontSize(10)
              .fontColor(Theme.TEXT_TERTIARY)
              .width('100%')
          }
        }
        .width('100%')
        .padding({ bottom: 18 })
      }
      .layoutWeight(1)
      .width('100%')
      .scrollBar(BarState.Auto)
    }
    .width('100%')
    .height('100%')
    .padding({ left: 14, right: 14, top: 10, bottom: 10 })
  }

  @Builder
  detailContent(d: QuickDetail) {
    Column({ space: 10 }) {
    // 1) 基础信息卡
    Column({ space: 6 }) {
      Row({ space: 8 }) {
        Text(d.title.length > 0 ? d.title : (d.caseNo.length > 0 ? d.caseNo : d.caseId))
          .fontSize(18)
          .fontWeight(FontWeight.Bold)
          .fontColor(Theme.TEXT_PRIMARY)
          .layoutWeight(1)
          .maxLines(3)
          .textOverflow({ overflow: TextOverflow.Ellipsis })
        Text(d.status.length > 0 ? d.status : '状态未知')
          .fontSize(10)
          .fontColor(this.statusBadgeFg(d.status))
          .padding({ left: 7, right: 7, top: 2, bottom: 2 })
          .backgroundColor(this.statusBadgeBg(d.status))
          .borderRadius(8)
          .maxLines(1)
      }
      .width('100%')
      .alignItems(VerticalAlign.Top)

      Text(`案号：${d.caseNo.length > 0 ? d.caseNo : '—'} · 案件ID：${d.caseId.length > 0 ? d.caseId : '—'}`)
        .fontSize(11)
        .fontColor(Theme.TEXT_SECONDARY)
        .width('100%')

      if (d.caseType.length > 0 || d.severity.length > 0 || d.owner.length > 0) {
        Text(`类别：${d.caseType.length > 0 ? d.caseType : '—'} · 等级：${d.severity.length > 0 ? d.severity : '—'} · 承办：${d.owner.length > 0 ? d.owner : '—'}`)
          .fontSize(11)
          .fontColor(Theme.TEXT_SECONDARY)
          .width('100%')
      }
      if (d.createdAt.length > 0 || d.occurredAt.length > 0) {
        Text(`创建：${d.createdAt.length > 0 ? formatRawTime(d.createdAt) : '—'}${d.occurredAt.length > 0 ? ` · 案发：${formatRawTime(d.occurredAt)}` : ''}`)
          .fontSize(11)
          .fontColor(Theme.TEXT_SECONDARY)
          .width('100%')
      }
      if (d.summary.length > 0) {
        Text(d.summary)
          .fontSize(12)
          .fontColor(Theme.TEXT_PRIMARY)
          .width('100%')
      }

      Flex({ wrap: FlexWrap.Wrap, justifyContent: FlexAlign.Start, alignItems: ItemAlign.Center }) {
        Text(`证据 ${this.countText(d.evidenceCount)}`)
          .fontSize(11)
          .fontColor(Theme.QUANTUM_BLUE)
          .padding({ left: 8, right: 8, top: 4, bottom: 4 })
          .backgroundColor(Theme.HALO_BLUE)
          .borderRadius(8)
          .margin({ right: 6, bottom: 4 })
        Text(`文书 ${this.countText(d.documentCount)}`)
          .fontSize(11)
          .fontColor(Theme.ACCENT_PURPLE)
          .padding({ left: 8, right: 8, top: 4, bottom: 4 })
          .backgroundColor(Theme.HALO_PURPLE)
          .borderRadius(8)
          .margin({ right: 6, bottom: 4 })
        Text(`期限 ${this.countText(d.deadlineCount)}`)
          .fontSize(11)
          .fontColor(Theme.WARNING)
          .padding({ left: 8, right: 8, top: 4, bottom: 4 })
          .backgroundColor('rgba(245,158,11,0.14)')
          .borderRadius(8)
          .margin({ right: 6, bottom: 4 })
        Text(`人员 ${this.countText(d.personCount)}`)
          .fontSize(11)
          .fontColor(Theme.ENERGY_CYAN)
          .padding({ left: 8, right: 8, top: 4, bottom: 4 })
          .backgroundColor(Theme.HALO_CYAN)
          .borderRadius(8)
          .margin({ right: 6, bottom: 4 })
      }
      .width('100%')

      Text(this.detailTimeText(d))
        .fontSize(10)
        .fontColor(Theme.TEXT_TERTIARY)
        .width('100%')
    }
    .width('100%')
    .padding(12)
    .backgroundColor(Theme.GLASS_CARD)
    .borderRadius(16)
    .border({ width: 1, color: Theme.GLASS_BORDER })

    // 2) 证据列表（前 N 条）
    Column({ space: 6 }) {
      Row({ space: 8 }) {
        Text(`证据（${this.countText(d.evidenceCount)}）`)
          .fontSize(13)
          .fontWeight(FontWeight.Medium)
          .fontColor(Theme.TEXT_PRIMARY)
        Blank()
        if (d.evidences.length > 0) {
          Text(`显示前 ${Math.min(MAX_EVIDENCE_SHOW, d.evidences.length)} 条`)
            .fontSize(10)
            .fontColor(Theme.TEXT_TERTIARY)
        }
      }
      .width('100%')

      if (d.evidences.length === 0) {
        Text('该案件暂无证据记录。')
          .fontSize(11)
          .fontColor(Theme.TEXT_TERTIARY)
          .width('100%')
      } else {
        ForEach(d.evidences.slice(0, MAX_EVIDENCE_SHOW), (ev: QuickEvidence, index: number) => {
          Column({ space: 3 }) {
            Row({ space: 6 }) {
              Text(this.evidenceName(ev))
                .fontSize(12)
                .fontWeight(FontWeight.Medium)
                .fontColor(Theme.TEXT_PRIMARY)
                .layoutWeight(1)
                .maxLines(1)
                .textOverflow({ overflow: TextOverflow.Ellipsis })
              if (ev.status.length > 0) {
                Text(ev.status)
                  .fontSize(9)
                  .fontColor(Theme.QUANTUM_BLUE)
                  .padding({ left: 5, right: 5, top: 1, bottom: 1 })
                  .backgroundColor(Theme.HALO_BLUE)
                  .borderRadius(6)
              }
            }
            .width('100%')
            Row({ space: 6 }) {
              Text(`类型：${ev.type.length > 0 ? ev.type : '—'}`)
                .fontSize(10)
                .fontColor(Theme.TEXT_SECONDARY)
              Blank()
              Text(ev.collectedAt.length > 0 ? formatRawTime(ev.collectedAt) : '时间未提供')
                .fontSize(10)
                .fontColor(Theme.TEXT_TERTIARY)
            }
            .width('100%')
            if (ev.description.length > 0 && ev.description !== ev.code) {
              Text(ev.description)
                .fontSize(10)
                .fontColor(Theme.TEXT_SECONDARY)
                .width('100%')
                .maxLines(2)
                .textOverflow({ overflow: TextOverflow.Ellipsis })
            }
          }
          .width('100%')
          .padding(8)
          .backgroundColor('#FFFFFF')
          .borderRadius(10)
          .border({ width: 1, color: Theme.GLASS_BORDER })
        }, (ev: QuickEvidence, index: number): string => `${ev.id}_${index}`)
      }
    }
    .width('100%')
    .padding(12)
    .backgroundColor(Theme.GLASS_CARD)
    .borderRadius(16)
    .border({ width: 1, color: Theme.GLASS_BORDER })

    // 3) 文书与期限概要
    Column({ space: 6 }) {
      Text('文书与期限概要')
        .fontSize(13)
        .fontWeight(FontWeight.Medium)
        .fontColor(Theme.TEXT_PRIMARY)
        .width('100%')
      Text(`文书 ${this.countText(d.documentCount)} 份 · 期限 ${this.countText(d.deadlineCount)} 项`)
        .fontSize(12)
        .fontColor(Theme.TEXT_PRIMARY)
        .width('100%')
      Text('文书：现有案件概览接口仅返回数量，未提供逐条明细。')
        .fontSize(10)
        .fontColor(Theme.TEXT_TERTIARY)
        .width('100%')

      if (d.deadlinesError.length > 0) {
        Text(`期限列表未获取：${d.deadlinesError}`)
          .fontSize(10)
          .fontColor(Theme.ERROR)
          .width('100%')
      } else if (d.deadlines.length === 0) {
        Text('该案件暂无期限记录。')
          .fontSize(10)
          .fontColor(Theme.TEXT_TERTIARY)
          .width('100%')
      } else {
        ForEach(d.deadlines.slice(0, MAX_DEADLINE_SHOW), (dl: QuickDeadline, index: number) => {
          Column({ space: 3 }) {
            Row({ space: 6 }) {
              Text(dl.nodeType.length > 0 ? dl.nodeType : '未命名期限节点')
                .fontSize(12)
                .fontWeight(FontWeight.Medium)
                .fontColor(Theme.TEXT_PRIMARY)
                .layoutWeight(1)
                .maxLines(1)
                .textOverflow({ overflow: TextOverflow.Ellipsis })
              if (dl.status.length > 0) {
                Text(dl.status)
                  .fontSize(9)
                  .fontColor(Theme.WARNING)
                  .padding({ left: 5, right: 5, top: 1, bottom: 1 })
                  .backgroundColor('rgba(245,158,11,0.14)')
                  .borderRadius(6)
              }
            }
            .width('100%')
            Row({ space: 6 }) {
              Text(`到期：${dl.dueAt.length > 0 ? formatRawTime(dl.dueAt) : '—'}`)
                .fontSize(10)
                .fontColor(Theme.TEXT_SECONDARY)
                .layoutWeight(1)
                .maxLines(1)
                .textOverflow({ overflow: TextOverflow.Ellipsis })
              if (dl.legalBasis.length > 0) {
                Text(dl.legalBasis)
                  .fontSize(9)
                  .fontColor(Theme.TEXT_TERTIARY)
                  .maxLines(1)
                  .textOverflow({ overflow: TextOverflow.Ellipsis })
                  .constraintSize({ maxWidth: 140 })
              }
            }
            .width('100%')
          }
          .width('100%')
          .padding(8)
          .backgroundColor('#FFFFFF')
          .borderRadius(10)
          .border({ width: 1, color: Theme.GLASS_BORDER })
        }, (dl: QuickDeadline, index: number): string => `${dl.id}_${index}`)
      }
    }
    .width('100%')
    .padding(12)
    .backgroundColor(Theme.GLASS_CARD)
    .borderRadius(16)
    .border({ width: 1, color: Theme.GLASS_BORDER })

    // 4) 待办
    Column({ space: 6 }) {
      Text(`待办（${d.todos.length}）`)
        .fontSize(13)
        .fontWeight(FontWeight.Medium)
        .fontColor(Theme.TEXT_PRIMARY)
        .width('100%')
      if (d.todosError.length > 0) {
        Text(`待办加载失败：${d.todosError}`)
          .fontSize(10)
          .fontColor(Theme.ERROR)
          .width('100%')
      } else if (d.todos.length === 0) {
        Text('该案件暂无关联待办。')
          .fontSize(10)
          .fontColor(Theme.TEXT_TERTIARY)
          .width('100%')
      } else {
        ForEach(d.todos, (t: QuickTodoItem, index: number) => {
          Column({ space: 2 }) {
            Row({ space: 6 }) {
              Text(t.title)
                .fontSize(12)
                .fontColor(Theme.TEXT_PRIMARY)
                .layoutWeight(1)
                .maxLines(2)
                .textOverflow({ overflow: TextOverflow.Ellipsis })
              Text(agentTodoStatusLabel(t.status))
                .fontSize(9)
                .fontColor(Theme.QUANTUM_BLUE)
                .padding({ left: 5, right: 5, top: 1, bottom: 1 })
                .backgroundColor(Theme.HALO_BLUE)
                .borderRadius(6)
            }
            .width('100%')
            if (t.agent.length > 0 || t.priority >= 0) {
              Text(`${t.agent.length > 0 ? `执行：${t.agent}` : ''}${t.agent.length > 0 ? ' · ' : ''}${agentTodoPriorityLabel(t.priority)}`)
                .fontSize(10)
                .fontColor(Theme.TEXT_TERTIARY)
                .width('100%')
            }
          }
          .width('100%')
          .padding(8)
          .backgroundColor('#FFFFFF')
          .borderRadius(10)
          .border({ width: 1, color: Theme.GLASS_BORDER })
        }, (t: QuickTodoItem, index: number): string => `${t.id}_${index}`)
      }
    }
    .width('100%')
    .padding(12)
    .backgroundColor(Theme.GLASS_CARD)
    .borderRadius(16)
    .border({ width: 1, color: Theme.GLASS_BORDER })

    // 5) 最近动态
    if (d.events.length > 0) {
      Column({ space: 6 }) {
        Text('最近动态')
          .fontSize(13)
          .fontWeight(FontWeight.Medium)
          .fontColor(Theme.TEXT_PRIMARY)
          .width('100%')
        ForEach(d.events.slice(0, MAX_EVENT_SHOW), (ev: QuickEvent, index: number) => {
          Row({ space: 8 }) {
            Text(ev.at.length > 0 ? formatRawTime(ev.at) : `#${ev.seq}`)
              .fontSize(10)
              .fontColor(Theme.TEXT_TERTIARY)
              .width(84)
            Column({ space: 2 }) {
              Text(`${ev.kind.length > 0 ? ev.kind : '事件'}${ev.actor.length > 0 ? ` · ${ev.actor}` : ''}`)
                .fontSize(11)
                .fontWeight(FontWeight.Medium)
                .fontColor(Theme.TEXT_PRIMARY)
                .width('100%')
              if (ev.detail.length > 0) {
                Text(ev.detail)
                  .fontSize(10)
                  .fontColor(Theme.TEXT_SECONDARY)
                  .width('100%')
                  .maxLines(2)
                  .textOverflow({ overflow: TextOverflow.Ellipsis })
              }
            }
            .layoutWeight(1)
          }
          .width('100%')
          .padding(8)
          .backgroundColor('#FFFFFF')
          .borderRadius(10)
          .border({ width: 1, color: Theme.GLASS_BORDER })
        }, (ev: QuickEvent, index: number): string => `${ev.seq}_${index}`)
      }
      .width('100%')
      .padding(12)
      .backgroundColor(Theme.GLASS_CARD)
      .borderRadius(16)
      .border({ width: 1, color: Theme.GLASS_BORDER })
    }
    }
    .width('100%')
  }
}
