// 主动助手首页（闻简端）：
// 1) 主动提醒扫描：POST {犀照base}/proactive/scan（body {"limit":50}，可按 case_id 过滤），
//    真实展示后端返回的 summary / counts（总数、已读数、按 kind、按 severity）/ warnings /
//    generated_at / requires_human_review，以及每条提醒（severity、kind、title、detail、
//    案号/案件名、source/ref、suggested_action、created_at、acked）；
//    前端按严重度（critical → high → medium → low → 未知）排序展示，同严重度保持服务端顺序。
// 2) 已读确认（写操作留痕审计）：POST {base}/proactive/ack（body {"id":..., "actor":"wenjian"}），
//    成功后该条标记已读并更新本地已读计数，再向后端重新拉取列表同步真实 counts；失败如实提示。
// 3) 筛选：按案件 ID 过滤（请求时传 case_id 给 scan）+ 按 kind 类型前端过滤。
// 未配置犀照地址 / 未配置令牌 / 服务器不可达时如实显示真实错误，绝不伪造数据。
// 页面由 Index 以全屏浮层方式打开（与 SyncStatusPage 相同）：{ onClose } 回调返回上一页。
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

const MAX_ITEMS: number = 50;
const SCAN_POLL_MS: number = 60000;

/** POST /proactive/scan 返回的一条提醒（解析后的展示结构） */
interface ProactiveItem {
  id: string;
  kind: string;
  severity: string;
  title: string;
  detail: string;
  caseId: string;
  caseNo: string;
  caseTitle: string;
  source: string;
  ref: string;
  suggestedAction: string;
  createdAt: string;
  acked: boolean;
  /** 服务端顺序（同严重度时保持稳定排序） */
  order: number;
}

interface KindCount {
  key: string;
  label: string;
  count: number;
}

interface KindOption {
  key: string;
  label: string;
}

interface ParsedScan {
  items: ProactiveItem[];
  total: number;
  acked: number;
  byKind: KindCount[];
  sevCritical: number;
  sevHigh: number;
  sevMedium: number;
  sevLow: number;
  countsDerived: boolean;
  summary: string;
  warnings: string[];
  generatedAt: string;
  requiresHumanReview: boolean;
}

interface HttpOutcome {
  ok: boolean;
  code: number;
  text: string;
  error: string;
}

const KNOWN_KINDS: string[] = ['deadline', 'todo', 'conflict', 'evidence', 'document', 'recon', 'other'];

const KIND_FILTERS: KindOption[] = [
  { key: 'all', label: '全部' },
  { key: 'deadline', label: '期限' },
  { key: 'todo', label: '待办' },
  { key: 'conflict', label: '冲突' },
  { key: 'evidence', label: '证据' },
  { key: 'document', label: '文书' },
  { key: 'recon', label: '重建' },
  { key: 'other', label: '其他' }
];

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

/** kind 规范化分组：已知 7 类原样返回，其余归入 other */
function kindGroup(kind: string): string {
  const k: string = kind.trim().toLowerCase();
  for (let i: number = 0; i < KNOWN_KINDS.length; i++) {
    if (k === KNOWN_KINDS[i]) {
      return k;
    }
  }
  return 'other';
}

function kindLabel(kind: string): string {
  const g: string = kindGroup(kind);
  if (g === 'deadline') {
    return '期限';
  }
  if (g === 'todo') {
    return '待办';
  }
  if (g === 'conflict') {
    return '冲突';
  }
  if (g === 'evidence') {
    return '证据';
  }
  if (g === 'document') {
    return '文书';
  }
  if (g === 'recon') {
    return '重建';
  }
  return '其他';
}

/** 严重度排序权重：critical → high → medium → low → 未知 */
function severityRank(sev: string): number {
  const s: string = sev.trim().toLowerCase();
  if (s === 'critical') {
    return 0;
  }
  if (s === 'high') {
    return 1;
  }
  if (s === 'medium') {
    return 2;
  }
  if (s === 'low') {
    return 3;
  }
  return 4;
}

function severityCount(rec: Record<string, Object>, key: string): number {
  return readNum(rec, [key], -1);
}

function severityObject(v: Object): Record<string, Object> | null {
  if (v === undefined || v === null || typeof v !== 'object' || Array.isArray(v)) {
    return null;
  }
  return v as Record<string, Object>;
}

function readKindCountMap(v: Object, target: Map<string, number>): boolean {
  const rec: Record<string, Object> | null = severityObject(v);
  if (rec === null) {
    return false;
  }
  const keys: string[] = Object.keys(rec);
  for (let i: number = 0; i < keys.length; i++) {
    const k: string = keys[i];
    const n: number = readNum(rec, [k], -1);
    if (n >= 0) {
      target.set(k, n);
    }
  }
  return keys.length > 0;
}

function kindCountsFromMap(map: Map<string, number>): KindCount[] {
  const out: KindCount[] = [];
  for (let i: number = 0; i < KNOWN_KINDS.length; i++) {
    const k: string = KNOWN_KINDS[i];
    const n: number | undefined = map.get(k);
    if (n !== undefined) {
      out.push({ key: k, label: kindLabel(k), count: n });
    }
  }
  // 其它未知 key 也真实展示（不丢弃）
  const extraKeys: string[] = [];
  map.forEach((value: number, key: string): void => {
    let known: boolean = false;
    for (let i: number = 0; i < KNOWN_KINDS.length; i++) {
      if (KNOWN_KINDS[i] === key) {
        known = true;
        break;
      }
    }
    if (!known) {
      extraKeys.push(key);
    }
  });
  for (let i: number = 0; i < extraKeys.length; i++) {
    const k: string = extraKeys[i];
    const n: number | undefined = map.get(k);
    if (n !== undefined) {
      out.push({ key: k, label: kindLabel(k), count: n });
    }
  }
  return out;
}

function deriveKindCounts(items: ProactiveItem[]): Map<string, number> {
  const map: Map<string, number> = new Map<string, number>();
  for (let i: number = 0; i < items.length; i++) {
    const k: string = kindGroup(items[i].kind);
    const cur: number | undefined = map.get(k);
    map.set(k, cur === undefined ? 1 : cur + 1);
  }
  return map;
}

/** 解析 POST /proactive/scan 响应 */
function parseScanResponse(text: string): ParsedScan {
  let obj: Record<string, Object>;
  try {
    obj = JSON.parse(text) as Record<string, Object>;
  } catch (e) {
    throw new AgentError('PROACTIVE_BAD_RESPONSE', '主动提醒扫描接口返回了无法解析的 JSON');
  }
  if (obj === null || typeof obj !== 'object') {
    throw new AgentError('PROACTIVE_BAD_RESPONSE', '主动提醒扫描接口返回格式异常');
  }
  if (obj['ok'] === false) {
    const m: string = agentBackendMessage(text);
    const code: string = agentGetString(obj, 'code');
    const baseMsg: string = m.length > 0 ? m : '主动提醒扫描接口返回失败';
    throw new AgentError('PROACTIVE_SCAN_REJECTED', code.length > 0 ? `${baseMsg}（${code}）` : baseMsg);
  }
  const rawItems: Object = obj['items'];
  if (!Array.isArray(rawItems)) {
    throw new AgentError('PROACTIVE_BAD_RESPONSE', '主动提醒接口响应缺少 items 数组');
  }
  const items: ProactiveItem[] = [];
  const arr: Object[] = rawItems as Object[];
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
    items.push({
      id: id,
      kind: agentGetString(rec, 'kind'),
      severity: agentGetString(rec, 'severity'),
      title: title,
      detail: valueToText(rec['detail'], 1200),
      caseId: agentGetString(rec, 'case_id'),
      caseNo: agentGetString(rec, 'case_no'),
      caseTitle: agentGetString(rec, 'case_title'),
      source: agentGetString(rec, 'source'),
      ref: agentGetString(rec, 'ref'),
      suggestedAction: valueToText(rec['suggested_action'], 600),
      createdAt: agentGetString(rec, 'created_at'),
      acked: readBool(rec, ['acked']),
      order: items.length
    });
  }

  // 前端按严重度真实排序（critical → high → medium → low → 未知；同级别保持服务端顺序）
  items.sort((a: ProactiveItem, b: ProactiveItem): number => {
    const ra: number = severityRank(a.severity);
    const rb: number = severityRank(b.severity);
    if (ra !== rb) {
      return ra - rb;
    }
    return a.order - b.order;
  });

  // counts 解析
  let total: number = -1;
  let acked: number = -1;
  let sevCritical: number = -1;
  let sevHigh: number = -1;
  let sevMedium: number = -1;
  let sevLow: number = -1;
  let byKind: KindCount[] = [];
  let countsDerived: boolean = false;
  const countsRec: Record<string, Object> | null = severityObject(obj['counts']);
  if (countsRec !== null) {
    total = readNum(countsRec, ['total'], -1);
    acked = readNum(countsRec, ['acked'], -1);
    const sevRec: Record<string, Object> | null = severityObject(countsRec['by_severity']);
    if (sevRec !== null) {
      sevCritical = severityCount(sevRec, 'critical');
      sevHigh = severityCount(sevRec, 'high');
      sevMedium = severityCount(sevRec, 'medium');
      sevLow = severityCount(sevRec, 'low');
    }
    const kindMap: Map<string, number> = new Map<string, number>();
    if (readKindCountMap(countsRec['by_kind'], kindMap)) {
      byKind = kindCountsFromMap(kindMap);
    }
  }

  // 缺失的统计按真实列表派生（并在界面注明，不编造）
  let derivedAcked: number = 0;
  let derivedCritical: number = 0;
  let derivedHigh: number = 0;
  let derivedMedium: number = 0;
  let derivedLow: number = 0;
  for (let i: number = 0; i < items.length; i++) {
    if (items[i].acked) {
      derivedAcked++;
    }
    const r: number = severityRank(items[i].severity);
    if (r === 0) {
      derivedCritical++;
    } else if (r === 1) {
      derivedHigh++;
    } else if (r === 2) {
      derivedMedium++;
    } else if (r === 3) {
      derivedLow++;
    }
  }
  if (total < 0 || total < items.length) {
    total = items.length;
    countsDerived = true;
  }
  if (acked < 0) {
    acked = derivedAcked;
    countsDerived = true;
  }
  if (sevCritical < 0) {
    sevCritical = derivedCritical;
    countsDerived = true;
  }
  if (sevHigh < 0) {
    sevHigh = derivedHigh;
    countsDerived = true;
  }
  if (sevMedium < 0) {
    sevMedium = derivedMedium;
    countsDerived = true;
  }
  if (sevLow < 0) {
    sevLow = derivedLow;
    countsDerived = true;
  }
  if (byKind.length === 0) {
    byKind = kindCountsFromMap(deriveKindCounts(items));
    if (items.length > 0) {
      countsDerived = true;
    }
  }
  // total 若小于后端 counts 给出的值，保留后端 total（允许按 limit 截断）
  const totalFromTop: number = readNum(obj, ['total'], -1);
  if (totalFromTop > total) {
    total = totalFromTop;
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
    items: items,
    total: total,
    acked: acked,
    byKind: byKind,
    sevCritical: sevCritical,
    sevHigh: sevHigh,
    sevMedium: sevMedium,
    sevLow: sevLow,
    countsDerived: countsDerived,
    summary: valueToText(obj['summary'], 1200),
    warnings: warnings,
    generatedAt: agentGetString(obj, 'generated_at'),
    requiresHumanReview: readBool(obj, ['requires_human_review'])
  };
}

@Component
export struct ProactiveHomePage {
  /** 关闭回调：由 Index 浮层传入（返回上一页） */
  onClose: () => void = (): void => {};

  /* ================= 配置状态 ================= */
  @State private cfgBase: string = '';
  @State private cfgTokenSet: boolean = false;

  /* ================= 提醒列表与统计 ================= */
  @State private items: ProactiveItem[] = [];
  @State private listLoading: boolean = false;
  @State private listBusy: boolean = false;
  @State private isRefreshing: boolean = false;
  @State private listError: string = '';
  @State private listUpdatedAt: number = 0;
  @State private countTotal: number = -1;
  @State private countAcked: number = -1;
  @State private kindCounts: KindCount[] = [];
  @State private sevCritical: number = -1;
  @State private sevHigh: number = -1;
  @State private sevMedium: number = -1;
  @State private sevLow: number = -1;
  @State private countsDerived: boolean = false;
  @State private scanSummary: string = '';
  @State private scanWarnings: string = '';
  @State private generatedAt: string = '';
  @State private requiresHumanReview: boolean = false;

  /* ================= 筛选 ================= */
  @State private caseFilter: string = '';
  @State private appliedCaseId: string = '';
  @State private kindFilter: string = 'all';

  /* ================= 已读确认 ================= */
  @State private ackingId: string = '';
  @State private ackError: string = '';
  @State private ackErrorId: string = '';
  @State private ackNotice: string = '';
  private ackSeq: number = 0;

  private listGen: number = 0;
  private timer: number = -1;
  private disposed: boolean = false;
  private scroller: Scroller = new Scroller();

  aboutToAppear(): void {
    this.disposed = false;
    this.startTimer();
    void this.loadItems(false);
  }

  aboutToDisappear(): void {
    this.disposed = true;
    this.listGen++;
    this.ackSeq++;
    this.ackingId = '';
    this.isRefreshing = false;
    // 在途请求已被 listGen 作废（其 finally 不会复位），这里显式复位加载状态避免恢复后一直“扫描中”
    this.listBusy = false;
    this.listLoading = false;
    this.stopTimer();
  }

  /* ================= 初始化与配置 ================= */

  private async ensureRepo(): Promise<void> {
    try {
      const ctx: common.UIAbilityContext = getContext(this) as common.UIAbilityContext;
      await agentRepo.ensureInit(ctx);
    } catch (e) {
      console.error(`[ProactiveHome] agentRepo init: ${JSON.stringify(e)}`);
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

  /** 真实 HTTP 调用（POST），带 X-Sync-Token；返回真实响应或真实错误原因 */
  private async callJson(path: string, bodyText: string): Promise<HttpOutcome> {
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
      'Content-Type': 'application/json',
      'X-Sync-Token': cfg.token.trim()
    };
    const req: http.HttpRequest = http.createHttp();
    try {
      const url: string = `${base}${path}`;
      const res: http.HttpResponse = await req.request(url, {
        method: http.RequestMethod.POST,
        header: header,
        extraData: bodyText,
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

  /* ================= 生命周期：定时刷新 ================= */

  private startTimer(): void {
    this.stopTimer();
    this.timer = setInterval((): void => {
      if (this.disposed || this.listBusy || this.ackingId.length > 0) {
        return;
      }
      void this.loadItems(false);
    }, SCAN_POLL_MS);
  }

  private stopTimer(): void {
    if (this.timer >= 0) {
      clearInterval(this.timer);
      this.timer = -1;
    }
  }

  /* ================= 数据加载 ================= */

  private retryRefresh(): void {
    if (this.isRefreshing || this.listBusy) {
      return;
    }
    this.isRefreshing = true;
    void this.loadItems(true);
  }

  private onPullRefresh(): void {
    if (this.listBusy || this.ackingId.length > 0) {
      this.isRefreshing = false;
      return;
    }
    this.isRefreshing = true;
    void this.loadItems(true);
  }

  private reloadList(): void {
    if (this.listBusy) {
      return;
    }
    void this.loadItems(true);
  }

  private async loadItems(manual: boolean): Promise<void> {
    if (this.listBusy) {
      if (manual) {
        this.isRefreshing = false;
      }
      return;
    }
    this.listBusy = true;
    this.listGen++;
    const gen: number = this.listGen;
    this.listError = '';
    this.listLoading = true;
    const filterId: string = this.caseFilter.trim();
    this.appliedCaseId = filterId;
    try {
      const body: Record<string, Object> = {};
      body['limit'] = MAX_ITEMS;
      if (filterId.length > 0) {
        body['case_id'] = filterId;
      }
      const outcome: HttpOutcome = await this.callJson('/proactive/scan', JSON.stringify(body));
      if (this.disposed || gen !== this.listGen) {
        return;
      }
      if (!outcome.ok) {
        throw new AgentError('PROACTIVE_SCAN_HTTP', outcome.error);
      }
      const parsed: ParsedScan = parseScanResponse(outcome.text);
      this.items = parsed.items;
      this.countTotal = parsed.total;
      this.countAcked = parsed.acked;
      this.kindCounts = parsed.byKind;
      this.sevCritical = parsed.sevCritical;
      this.sevHigh = parsed.sevHigh;
      this.sevMedium = parsed.sevMedium;
      this.sevLow = parsed.sevLow;
      this.countsDerived = parsed.countsDerived;
      this.scanSummary = parsed.summary;
      this.scanWarnings = parsed.warnings.join('；');
      this.generatedAt = parsed.generatedAt;
      this.requiresHumanReview = parsed.requiresHumanReview;
      this.listError = '';
      this.listUpdatedAt = Date.now();
      if (manual && !this.disposed) {
        promptAction.showToast({ message: `主动提醒已更新：${this.items.length} 条` });
      }
    } catch (e) {
      if (this.disposed || gen !== this.listGen) {
        return;
      }
      this.listError = agentErrorMessage(e);
    } finally {
      if (gen === this.listGen) {
        this.listBusy = false;
        if (!this.disposed) {
          this.listLoading = false;
          if (manual) {
            this.isRefreshing = false;
          }
        }
      }
    }
  }

  /* ================= 已读确认 ================= */

  private applyAckedLocal(id: string): void {
    let wasAcked: boolean = false;
    const updated: ProactiveItem[] = [];
    for (let i: number = 0; i < this.items.length; i++) {
      const it: ProactiveItem = this.items[i];
      if (it.id === id) {
        wasAcked = it.acked;
        updated.push({
          id: it.id,
          kind: it.kind,
          severity: it.severity,
          title: it.title,
          detail: it.detail,
          caseId: it.caseId,
          caseNo: it.caseNo,
          caseTitle: it.caseTitle,
          source: it.source,
          ref: it.ref,
          suggestedAction: it.suggestedAction,
          createdAt: it.createdAt,
          acked: true,
          order: it.order
        });
      } else {
        updated.push(it);
      }
    }
    this.items = updated;
    if (!wasAcked && this.countAcked >= 0) {
      this.countAcked = this.countAcked + 1;
    }
  }

  private async ackItem(item: ProactiveItem): Promise<void> {
    if (this.ackingId.length > 0) {
      return;
    }
    if (item.id.length === 0) {
      this.ackError = '该提醒缺少 id，无法确认已读';
      this.ackErrorId = '';
      promptAction.showToast({ message: '该提醒缺少 id，无法确认已读' });
      return;
    }
    this.ackingId = item.id;
    this.ackError = '';
    this.ackErrorId = '';
    this.ackSeq++;
    const seq: number = this.ackSeq;
    const body: Record<string, Object> = {};
    body['id'] = item.id;
    body['actor'] = 'wenjian';
    const outcome: HttpOutcome = await this.callJson('/proactive/ack', JSON.stringify(body));
    if (this.disposed || seq !== this.ackSeq) {
      return;
    }
    if (!outcome.ok) {
      this.ackingId = '';
      this.ackError = outcome.error;
      this.ackErrorId = item.id;
      promptAction.showToast({ message: '确认已读失败，已显示真实原因' });
      return;
    }
    let resp: Record<string, Object> | null = null;
    try {
      resp = JSON.parse(outcome.text) as Record<string, Object>;
    } catch (e) {
      resp = null;
    }
    if (resp === null || typeof resp !== 'object') {
      this.ackingId = '';
      const snippet: string = outcome.text.length > 120 ? outcome.text.substring(0, 120) + '…' : outcome.text;
      this.ackError = `已读接口返回了无法解析的 JSON：${snippet}`;
      this.ackErrorId = item.id;
      promptAction.showToast({ message: '确认已读失败：响应无法解析' });
      return;
    }
    if (resp['ok'] !== true) {
      this.ackingId = '';
      const m: string = agentBackendMessage(outcome.text);
      const code: string = agentGetString(resp, 'code');
      const baseMsg: string = m.length > 0 ? m : '已读接口返回失败';
      this.ackError = code.length > 0 ? `${baseMsg}（${code}）` : baseMsg;
      this.ackErrorId = item.id;
      promptAction.showToast({ message: '确认已读失败，已显示真实原因' });
      return;
    }
    const backendMsg: string = agentGetString(resp, 'message');
    const ackedOk: boolean = resp['acked'] === true;
    const auditOk: boolean = resp['audit'] === true;
    this.ackingId = '';
    this.ackError = '';
    this.ackErrorId = '';
    this.applyAckedLocal(item.id);
    const title: string = item.title.length > 0 ? item.title : (item.id.length > 0 ? item.id : '提醒');
    const parts: string[] = [];
    parts.push(`已确认已读：「${title}」`);
    if (!ackedOk) {
      parts.push('后端未返回 acked=true');
    }
    if (auditOk) {
      parts.push('已写入审计');
    }
    if (backendMsg.length > 0) {
      parts.push(backendMsg);
    }
    this.ackNotice = parts.join(' · ');
    promptAction.showToast({ message: backendMsg.length > 0 ? backendMsg : '已标记为已读' });
    // 重新拉取列表以同步后端真实 counts 与字段
    void this.loadItems(false);
  }

  /* ================= 展示辅助 ================= */

  private visibleItems(): ProactiveItem[] {
    const out: ProactiveItem[] = [];
    for (let i: number = 0; i < this.items.length; i++) {
      const it: ProactiveItem = this.items[i];
      if (this.kindFilter === 'all' || kindGroup(it.kind) === this.kindFilter) {
        out.push(it);
      }
    }
    return out;
  }

  private kindCountOf(key: string): number {
    for (let i: number = 0; i < this.kindCounts.length; i++) {
      if (this.kindCounts[i].key === key) {
        return this.kindCounts[i].count;
      }
    }
    return -1;
  }

  private kindFilterText(opt: KindOption): string {
    if (opt.key === 'all') {
      const n: number = this.countTotal >= 0 ? this.countTotal : this.items.length;
      return `全部 ${n}`;
    }
    if (opt.key === 'other') {
      // 「其他」包含 other 及未枚举 kind：无精确 count 时只显示标签
      const c: number = this.kindCountOf('other');
      return c >= 0 ? `${opt.label} ${c}` : opt.label;
    }
    const c: number = this.kindCountOf(opt.key);
    return c >= 0 ? `${opt.label} ${c}` : opt.label;
  }

  private countText(n: number): string {
    return n >= 0 ? `${n}` : '—';
  }

  private unackedCount(): number {
    if (this.countTotal >= 0 && this.countAcked >= 0) {
      const v: number = this.countTotal - this.countAcked;
      return v >= 0 ? v : 0;
    }
    return -1;
  }

  private severityLabel(sev: string): string {
    const s: string = sev.trim().toLowerCase();
    if (s === 'critical') {
      return '紧急';
    }
    if (s === 'high') {
      return '高';
    }
    if (s === 'medium') {
      return '中';
    }
    if (s === 'low') {
      return '低';
    }
    return sev.trim().length > 0 ? sev.trim() : '未分级';
  }

  private severityFg(sev: string): string {
    const s: string = sev.trim().toLowerCase();
    if (s === 'critical') {
      return '#B91C1C';
    }
    if (s === 'high') {
      return '#EA580C';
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
    if (s === 'critical') {
      return 'rgba(185,28,28,0.16)';
    }
    if (s === 'high') {
      return 'rgba(234,88,12,0.16)';
    }
    if (s === 'medium') {
      return 'rgba(245,158,11,0.16)';
    }
    if (s === 'low') {
      return Theme.HALO_BLUE;
    }
    return 'rgba(148,163,184,0.16)';
  }

  private kindFg(kind: string): string {
    const g: string = kindGroup(kind);
    if (g === 'deadline') {
      return Theme.ERROR;
    }
    if (g === 'todo') {
      return Theme.QUANTUM_BLUE;
    }
    if (g === 'conflict') {
      return Theme.WARNING;
    }
    if (g === 'evidence') {
      return Theme.SUCCESS;
    }
    if (g === 'document') {
      return Theme.ACCENT_PURPLE;
    }
    if (g === 'recon') {
      return Theme.ENERGY_CYAN;
    }
    return Theme.TEXT_SECONDARY;
  }

  private kindBg(kind: string): string {
    const g: string = kindGroup(kind);
    if (g === 'deadline') {
      return 'rgba(239,68,68,0.12)';
    }
    if (g === 'todo') {
      return Theme.HALO_BLUE;
    }
    if (g === 'conflict') {
      return 'rgba(245,158,11,0.14)';
    }
    if (g === 'evidence') {
      return 'rgba(16,185,129,0.12)';
    }
    if (g === 'document') {
      return Theme.HALO_PURPLE;
    }
    if (g === 'recon') {
      return Theme.HALO_CYAN;
    }
    return 'rgba(148,163,184,0.16)';
  }

  private caseLine(c: ProactiveItem): string {
    const parts: string[] = [];
    if (c.caseNo.length > 0) {
      parts.push(`案号：${c.caseNo}`);
    }
    if (c.caseTitle.length > 0) {
      parts.push(`案件：${c.caseTitle}`);
    }
    if (c.caseId.length > 0) {
      parts.push(`案件ID：${c.caseId}`);
    }
    if (parts.length === 0) {
      return '关联案件：（未关联案件）';
    }
    return parts.join(' · ');
  }

  private refLine(c: ProactiveItem): string {
    const parts: string[] = [];
    if (c.source.length > 0) {
      parts.push(`来源：${c.source}`);
    }
    if (c.ref.length > 0) {
      parts.push(`引用：${c.ref}`);
    }
    if (c.id.length > 0) {
      parts.push(`ID：${c.id}`);
    }
    return parts.join(' · ');
  }

  private filterLine(): string {
    const casePart: string = this.appliedCaseId.length > 0
      ? `案件 ${this.appliedCaseId}`
      : '全部案件';
    const kindPart: string = this.kindFilter === 'all' ? '全部类型' : `${kindLabel(this.kindFilter)}`;
    return `当前筛选：${casePart} · ${kindPart} · 最多显示 ${MAX_ITEMS} 条`;
  }

  private hasAnyFilter(): boolean {
    return this.caseFilter.trim().length > 0 || this.appliedCaseId.length > 0 || this.kindFilter !== 'all';
  }

  private footerText(shown: number): string {
    const totalPart: string = this.countTotal > this.items.length
      ? ` / 后端总数 ${this.countTotal} 条（已限制显示，可按案件 ID 过滤）`
      : ` 条（后端总数 ${this.countTotal}）`;
    const timePart: string = this.listUpdatedAt > 0 ? ` · 更新于 ${formatTs(this.listUpdatedAt)}` : '';
    return `当前显示 ${shown} / 列表 ${this.items.length}${totalPart}${timePart} · 按严重度排序（critical → low）· 数据来源：犀照 /proactive/scan`;
  }

  /* ================= UI ================= */

  @Builder
  topBar() {
    Row({ space: 10 }) {
      Button('关闭')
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
        Text('主动助手')
          .fontSize(21)
          .fontWeight(FontWeight.Bold)
          .fontColor(Theme.TEXT_PRIMARY)
        Text('期限 · 待办 · 冲突 · 证据 主动提醒（与犀照主动助手联动）')
          .fontSize(10)
          .fontColor(Theme.TEXT_SECONDARY)
          .maxLines(1)
          .textOverflow({ overflow: TextOverflow.Ellipsis })
      }
      .alignItems(HorizontalAlign.Start)
      .layoutWeight(1)
      Button(this.isRefreshing || this.listBusy ? '刷新中…' : '刷新')
        .fontSize(13)
        .fontWeight(FontWeight.Medium)
        .height(34)
        .fontColor('#FFFFFF')
        .backgroundColor(Theme.QUANTUM_BLUE)
        .borderRadius(12)
        .enabled(!this.isRefreshing && !this.listBusy)
        .onClick((): void => {
          this.retryRefresh();
        })
    }
    .width('100%')
    .padding({ top: 6 })
    .alignItems(VerticalAlign.Center)
  }

  @Builder
  overviewCard() {
    Column({ space: 6 }) {
      Row({ space: 6 }) {
        Text('主动提醒概览')
          .fontSize(13)
          .fontWeight(FontWeight.Medium)
          .fontColor(Theme.TEXT_PRIMARY)
        Blank()
        if (this.listLoading || this.listBusy) {
          Text('扫描中…')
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

      if (this.listError.length > 0) {
        Column({ space: 5 }) {
          Text(`主动提醒加载失败：${this.listError}`)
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
                this.reloadList();
              })
          }
          .width('100%')
        }
        .width('100%')
        .padding(8)
        .backgroundColor('rgba(239,68,68,0.08)')
        .borderRadius(10)
        .border({ width: 1, color: 'rgba(239,68,68,0.25)' })
      } else if (this.listLoading && this.items.length === 0) {
        Row({ space: 8 }) {
          LoadingProgress()
            .width(18)
            .height(18)
            .color(Theme.QUANTUM_BLUE)
          Text('正在从犀照扫描主动提醒（/proactive/scan）…')
            .fontSize(11)
            .fontColor(Theme.TEXT_SECONDARY)
        }
        .width('100%')
        .alignItems(VerticalAlign.Center)
      } else if (this.items.length === 0 && this.listUpdatedAt === 0) {
        Text(this.cfgBase.length === 0
          ? '未配置犀照服务地址，无法获取主动提醒。请在「更多 → 设置 → 同步与令牌」填写后重试。'
          : '尚未获取主动提醒数据，请点击刷新重试。')
          .fontSize(11)
          .fontColor(Theme.TEXT_SECONDARY)
          .width('100%')
          .maxLines(3)
          .textOverflow({ overflow: TextOverflow.Ellipsis })
      } else {
        if (this.scanSummary.length > 0) {
          Text(this.scanSummary)
            .fontSize(11)
            .fontColor(Theme.TEXT_PRIMARY)
            .width('100%')
            .maxLines(3)
            .textOverflow({ overflow: TextOverflow.Ellipsis })
        }
        Flex({ wrap: FlexWrap.Wrap, justifyContent: FlexAlign.Start, alignItems: ItemAlign.Center }) {
          Text(`总数 ${this.countText(this.countTotal)}`)
            .fontSize(11)
            .fontColor(Theme.QUANTUM_BLUE)
            .padding({ left: 8, right: 8, top: 3, bottom: 3 })
            .backgroundColor(Theme.HALO_BLUE)
            .borderRadius(8)
            .margin({ right: 6, bottom: 4 })
          Text(`未读 ${this.countText(this.unackedCount())}`)
            .fontSize(11)
            .fontColor(Theme.WARNING)
            .padding({ left: 8, right: 8, top: 3, bottom: 3 })
            .backgroundColor('rgba(245,158,11,0.16)')
            .borderRadius(8)
            .margin({ right: 6, bottom: 4 })
          Text(`已读 ${this.countText(this.countAcked)}`)
            .fontSize(11)
            .fontColor(Theme.SUCCESS)
            .padding({ left: 8, right: 8, top: 3, bottom: 3 })
            .backgroundColor('rgba(16,185,129,0.14)')
            .borderRadius(8)
            .margin({ right: 6, bottom: 4 })
        }
        .width('100%')

        // 按严重度统计（来自 counts.by_severity；缺失时按列表派生并标注）
        Flex({ wrap: FlexWrap.Wrap, justifyContent: FlexAlign.Start, alignItems: ItemAlign.Center }) {
          if (this.sevCritical >= 0) {
            Text(`紧急 ${this.sevCritical}`)
              .fontSize(11)
              .fontColor(this.severityFg('critical'))
              .padding({ left: 8, right: 8, top: 3, bottom: 3 })
              .backgroundColor(this.severityBg('critical'))
              .borderRadius(8)
              .margin({ right: 6, bottom: 4 })
          }
          if (this.sevHigh >= 0) {
            Text(`高 ${this.sevHigh}`)
              .fontSize(11)
              .fontColor(this.severityFg('high'))
              .padding({ left: 8, right: 8, top: 3, bottom: 3 })
              .backgroundColor(this.severityBg('high'))
              .borderRadius(8)
              .margin({ right: 6, bottom: 4 })
          }
          if (this.sevMedium >= 0) {
            Text(`中 ${this.sevMedium}`)
              .fontSize(11)
              .fontColor(this.severityFg('medium'))
              .padding({ left: 8, right: 8, top: 3, bottom: 3 })
              .backgroundColor(this.severityBg('medium'))
              .borderRadius(8)
              .margin({ right: 6, bottom: 4 })
          }
          if (this.sevLow >= 0) {
            Text(`低 ${this.sevLow}`)
              .fontSize(11)
              .fontColor(this.severityFg('low'))
              .padding({ left: 8, right: 8, top: 3, bottom: 3 })
              .backgroundColor(this.severityBg('low'))
              .borderRadius(8)
              .margin({ right: 6, bottom: 4 })
          }
        }
        .width('100%')

        // 按 kind 统计（来自 counts.by_kind；缺失时按列表派生）
        if (this.kindCounts.length > 0) {
          Flex({ wrap: FlexWrap.Wrap, justifyContent: FlexAlign.Start, alignItems: ItemAlign.Center }) {
            ForEach(this.kindCounts, (kc: KindCount) => {
              Text(`${kc.label} ${kc.count}`)
                .fontSize(10)
                .fontColor(Theme.TEXT_SECONDARY)
                .padding({ left: 7, right: 7, top: 2, bottom: 2 })
                .backgroundColor('#FFFFFF')
                .borderRadius(7)
                .border({ width: 1, color: Theme.GLASS_BORDER })
                .margin({ right: 6, bottom: 4 })
            }, (kc: KindCount): string => `${kc.key}_${kc.count}`)
          }
          .width('100%')
        }
        if (this.countsDerived) {
          Text('注：后端 counts 不完整，缺失项按当前列表真实统计派生。')
            .fontSize(9)
            .fontColor(Theme.TEXT_TERTIARY)
            .width('100%')
        }
        if (this.generatedAt.length > 0) {
          Text(`生成时间：${this.generatedAt}`)
            .fontSize(10)
            .fontColor(Theme.TEXT_TERTIARY)
            .width('100%')
            .maxLines(1)
            .textOverflow({ overflow: TextOverflow.Ellipsis })
        }
        if (this.scanWarnings.length > 0) {
          Text(`提示：${this.scanWarnings}`)
            .fontSize(10)
            .fontColor(Theme.WARNING)
            .width('100%')
            .maxLines(3)
            .textOverflow({ overflow: TextOverflow.Ellipsis })
        }
        if (this.requiresHumanReview) {
          Text('后端标记：需要人工复核（requires_human_review）。已读确认仅记录处理状态，不代表复核结论。')
            .fontSize(10)
            .fontColor(Theme.WARNING)
            .width('100%')
            .maxLines(2)
            .textOverflow({ overflow: TextOverflow.Ellipsis })
        }
        Text(`每 ${SCAN_POLL_MS / 1000}s 自动扫描 · 可下拉刷新`)
          .fontSize(9)
          .fontColor(Theme.TEXT_TERTIARY)
          .width('100%')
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
  filterPanel() {
    Column({ space: 6 }) {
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
            this.reloadList();
          })
        if (this.caseFilter.length > 0 || this.appliedCaseId.length > 0) {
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
              this.reloadList();
            })
        }
      }
      .width('100%')
      .alignItems(VerticalAlign.Center)

      // kind 类型筛选（前端过滤）
      Flex({ wrap: FlexWrap.Wrap, justifyContent: FlexAlign.Start, alignItems: ItemAlign.Center }) {
        ForEach(KIND_FILTERS, (opt: KindOption) => {
          Text(this.kindFilterText(opt))
            .fontSize(11)
            .fontWeight(this.kindFilter === opt.key ? FontWeight.Medium : FontWeight.Normal)
            .fontColor(this.kindFilter === opt.key ? '#FFFFFF' : Theme.TEXT_SECONDARY)
            .padding({ left: 10, right: 10, top: 5, bottom: 5 })
            .backgroundColor(this.kindFilter === opt.key ? Theme.QUANTUM_BLUE : '#FFFFFF')
            .borderRadius(10)
            .border({ width: 1, color: this.kindFilter === opt.key ? Theme.QUANTUM_BLUE : Theme.GLASS_BORDER })
            .margin({ right: 6, bottom: 4 })
            .onClick((): void => {
              this.kindFilter = opt.key;
            })
        }, (opt: KindOption): string => opt.key)
      }
      .width('100%')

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
  itemCard(c: ProactiveItem, index: number) {
    Column({ space: 6 }) {
      Row({ space: 6 }) {
        Text(`严重度：${this.severityLabel(c.severity)}`)
          .fontSize(9)
          .fontWeight(FontWeight.Medium)
          .fontColor(this.severityFg(c.severity))
          .padding({ left: 6, right: 6, top: 2, bottom: 2 })
          .backgroundColor(this.severityBg(c.severity))
          .borderRadius(6)
          .maxLines(1)
        Text(kindLabel(c.kind))
          .fontSize(9)
          .fontColor(this.kindFg(c.kind))
          .padding({ left: 6, right: 6, top: 2, bottom: 2 })
          .backgroundColor(this.kindBg(c.kind))
          .borderRadius(6)
          .maxLines(1)
        if (c.acked) {
          Text('已读')
            .fontSize(9)
            .fontColor(Theme.SUCCESS)
            .padding({ left: 6, right: 6, top: 2, bottom: 2 })
            .backgroundColor('rgba(16,185,129,0.14)')
            .borderRadius(6)
            .maxLines(1)
        } else {
          Text('未读')
            .fontSize(9)
            .fontColor(Theme.WARNING)
            .padding({ left: 6, right: 6, top: 2, bottom: 2 })
            .backgroundColor('rgba(245,158,11,0.16)')
            .borderRadius(6)
            .maxLines(1)
        }
        Blank()
        if (c.createdAt.length > 0) {
          Text(c.createdAt)
            .fontSize(9)
            .fontColor(Theme.TEXT_TERTIARY)
            .maxLines(1)
            .textOverflow({ overflow: TextOverflow.Ellipsis })
            .constraintSize({ maxWidth: 120 })
        }
      }
      .width('100%')
      .alignItems(VerticalAlign.Center)

      Text(c.title.length > 0 ? c.title : '（未命名提醒）')
        .fontSize(14)
        .fontWeight(FontWeight.Medium)
        .fontColor(Theme.TEXT_PRIMARY)
        .width('100%')
        .maxLines(2)
        .textOverflow({ overflow: TextOverflow.Ellipsis })

      if (c.detail.length > 0) {
        Text(c.detail)
          .fontSize(11)
          .fontColor(Theme.TEXT_PRIMARY)
          .width('100%')
          .maxLines(4)
          .textOverflow({ overflow: TextOverflow.Ellipsis })
      }

      Text(this.caseLine(c))
        .fontSize(10)
        .fontColor(Theme.TEXT_SECONDARY)
        .width('100%')
        .maxLines(2)
        .textOverflow({ overflow: TextOverflow.Ellipsis })

      if (this.refLine(c).length > 0) {
        Text(this.refLine(c))
          .fontSize(10)
          .fontColor(Theme.TEXT_SECONDARY)
          .width('100%')
          .maxLines(2)
          .textOverflow({ overflow: TextOverflow.Ellipsis })
      }

      if (c.suggestedAction.length > 0) {
        Text(`建议：${c.suggestedAction}`)
          .fontSize(11)
          .fontColor(Theme.QUANTUM_BLUE)
          .width('100%')
          .padding(7)
          .backgroundColor(Theme.BG_SOFT)
          .borderRadius(9)
          .border({ width: 1, color: Theme.GLASS_BORDER })
          .maxLines(3)
          .textOverflow({ overflow: TextOverflow.Ellipsis })
      }

      Row({ space: 8 }) {
        if (c.kind.length > 0) {
          Text(`类型：${kindLabel(c.kind)}${c.kind.trim().toLowerCase() !== kindGroup(c.kind) ? `（${c.kind}）` : ''}`)
            .fontSize(9)
            .fontColor(Theme.TEXT_TERTIARY)
            .layoutWeight(1)
            .maxLines(1)
            .textOverflow({ overflow: TextOverflow.Ellipsis })
        } else {
          Blank()
        }
        if (c.acked) {
          Text('已确认已读')
            .fontSize(11)
            .fontColor(Theme.SUCCESS)
            .padding({ left: 10, right: 10, top: 5, bottom: 5 })
            .backgroundColor('rgba(16,185,129,0.12)')
            .borderRadius(10)
            .maxLines(1)
        } else {
          Button(this.ackingId === c.id ? '提交中…' : '标为已读')
            .fontSize(11)
            .fontWeight(FontWeight.Medium)
            .fontColor('#FFFFFF')
            .backgroundColor(this.ackingId.length > 0 ? Theme.TEXT_TERTIARY : Theme.QUANTUM_BLUE)
            .borderRadius(10)
            .height(32)
            .enabled(this.ackingId.length === 0)
            .onClick((): void => {
              void this.ackItem(c);
            })
        }
      }
      .width('100%')
      .alignItems(VerticalAlign.Center)

      if (this.ackError.length > 0 && this.ackErrorId === c.id) {
        Text(`确认已读失败：${this.ackError}`)
          .fontSize(11)
          .fontColor(Theme.ERROR)
          .width('100%')
          .maxLines(4)
          .textOverflow({ overflow: TextOverflow.Ellipsis })
      }
    }
    .width('100%')
    .padding(12)
    .backgroundColor(c.acked ? 'rgba(255,255,255,0.72)' : '#FFFFFF')
    .borderRadius(14)
    .border({ width: 1, color: Theme.GLASS_BORDER })
    .shadow({ radius: 8, color: 'rgba(15,23,42,0.05)', offsetY: 2 })
  }

  @Builder
  noticeBanner() {
    Row({ space: 8 }) {
      Text(this.ackNotice)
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
          this.ackNotice = '';
        })
    }
    .width('100%')
    .padding(10)
    .backgroundColor('rgba(16,185,129,0.1)')
    .borderRadius(12)
    .border({ width: 1, color: 'rgba(16,185,129,0.3)' })
  }

  @Builder
  listLoadingBox() {
    Column({ space: 8 }) {
      LoadingProgress()
        .width(32)
        .height(32)
        .color(Theme.QUANTUM_BLUE)
      Text('正在从犀照拉取主动提醒（/proactive/scan）…')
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
      Text(this.listError.length > 0 ? '未能加载主动提醒' : '暂无主动提醒')
        .fontSize(15)
        .fontWeight(FontWeight.Medium)
        .fontColor(this.listError.length > 0 ? Theme.ERROR : Theme.TEXT_PRIMARY)
      Text(this.listError.length > 0
        ? '当前没有可展示的提醒数据（未显示任何伪造内容），请检查配置与网络后重试。'
        : (this.appliedCaseId.length > 0
          ? `案件 ${this.appliedCaseId} 下暂无主动提醒，可清除筛选查看全部。`
          : (this.kindFilter !== 'all'
            ? `「${kindLabel(this.kindFilter)}」类型下暂无提醒，可切换类型筛选。`
            : '犀照返回的提醒列表为空，说明当前没有需要关注的期限/待办/冲突/证据提醒。')))
        .fontSize(11)
        .fontColor(Theme.TEXT_SECONDARY)
        .width('100%')
        .textAlign(TextAlign.Center)
        .maxLines(4)
        .textOverflow({ overflow: TextOverflow.Ellipsis })
      if (this.kindFilter !== 'all' && this.items.length > 0) {
        Button('清除类型筛选')
          .fontSize(13)
          .fontWeight(FontWeight.Medium)
          .fontColor('#FFFFFF')
          .backgroundColor(Theme.QUANTUM_BLUE)
          .borderRadius(12)
          .height(38)
          .onClick((): void => {
            this.kindFilter = 'all';
          })
      }
      Button('刷新')
        .fontSize(13)
        .fontWeight(FontWeight.Medium)
        .fontColor('#FFFFFF')
        .backgroundColor(Theme.QUANTUM_BLUE)
        .borderRadius(12)
        .height(38)
        .enabled(!this.listBusy)
        .onClick((): void => {
          this.reloadList();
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
            this.overviewCard()
          }

          ListItem() {
            this.filterPanel()
          }

          if (this.ackNotice.length > 0) {
            ListItem() {
              this.noticeBanner()
            }
          }

          if (this.items.length === 0 && this.listLoading && this.listError.length === 0) {
            ListItem() {
              this.listLoadingBox()
            }
          } else if (this.items.length === 0 && !this.listBusy) {
            ListItem() {
              this.listEmptyBox()
            }
          } else if (this.visibleItems().length === 0) {
            ListItem() {
              this.listEmptyBox()
            }
          } else {
            ForEach(this.visibleItems(), (c: ProactiveItem, index: number) => {
              ListItem() {
                this.itemCard(c, index)
              }
            }, (c: ProactiveItem, index: number): string => `${c.id}_${index}_${c.acked ? '1' : '0'}_${c.severity}`)

            ListItem() {
              Text(this.footerText(this.visibleItems().length))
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
