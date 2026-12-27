// 态势上报与轻提示的纯逻辑（无平台依赖，可被 Node 离线转译测试）。
// 覆盖：presence payload 组装与脱敏、导航页/活动映射、push 响应解析、未读状态机（PushInbox）。
export const PRESENCE_APP: string = 'wenjian';
export const PRESENCE_PAGE_VALUES: string[] = [
  'meeting', 'minutes', 'recon', 'scan', 'knowledge', 'settings', 'agent', 'more'
];
export const PRESENCE_ACTIVITY_VALUES: string[] = [
  'idle', 'meeting_recording', 'meeting_paused', 'scanning_3d', 'cooperate_scan',
  'capturing', 'viewing_knowledge', 'viewing_evidence', 'recon', 'minutes', 'settings'
];
export const ACTIVE_ACTIVITIES: string[] = [
  'meeting_recording', 'scanning_3d', 'cooperate_scan', 'capturing'
];
export const PUSH_KINDS: string[] = ['info', 'hint', 'action', 'file', 'record'];
export const PRESENCE_MAX_DETAIL_KEYS: number = 16;
export const PRESENCE_MAX_STRING_LEN: number = 120;

export function normalizePresencePage(page: string): string {
  const p: string = (page ?? '').trim();
  return PRESENCE_PAGE_VALUES.indexOf(p) >= 0 ? p : 'more';
}

export function normalizePresenceActivity(activity: string): string {
  const a: string = (activity ?? '').trim();
  return PRESENCE_ACTIVITY_VALUES.indexOf(a) >= 0 ? a : 'idle';
}

export function isActiveActivity(activity: string): boolean {
  return ACTIVE_ACTIVITIES.indexOf((activity ?? '').trim()) >= 0;
}

function trimText(raw: string, maxLen: number): string {
  return (raw ?? '').replace(/[\r\n\t]+/g, ' ').trim().substring(0, maxLen);
}

const SENSITIVE_KEY_RE: RegExp =
  /(pass(word)?|pwd|token|secret|api[_-]?key|private[_-]?key|credential|content|transcript|audio|utterance|caption|body|text|message)/i;

/** 仅保留可公开摘要的标量字段（活动/计数/编号/工具名），不上传正文、密钥、令牌等敏感文本 */
export function sanitizeDetail(raw: Record<string, Object> | undefined | null): Record<string, Object> {
  const out: Record<string, Object> = {};
  if (raw === undefined || raw === null) {
    return out;
  }
  const keys: string[] = Object.keys(raw);
  let kept: number = 0;
  for (let i: number = 0; i < keys.length && kept < PRESENCE_MAX_DETAIL_KEYS; i++) {
    const k: string = (keys[i] ?? '').trim();
    if (k.length === 0 || k.length > 48) {
      continue;
    }
    if (SENSITIVE_KEY_RE.test(k)) {
      continue;
    }
    const v: Object = raw[keys[i]];
    if (v === undefined || v === null) {
      continue;
    }
    const tv: string = typeof v;
    if (tv === 'string') {
      const s: string = trimText(v as string, PRESENCE_MAX_STRING_LEN);
      if (s.length > 0) {
        out[k] = s;
        kept++;
      }
    } else if (tv === 'boolean') {
      out[k] = v as boolean;
      kept++;
    } else if (tv === 'number') {
      const n: number = v as number;
      if (!isNaN(n) && isFinite(n)) {
        out[k] = n;
        kept++;
      }
    }
    // 嵌套对象 / 数组 / 函数等一律丢弃
  }
  return out;
}

export interface PresenceInput {
  deviceId: string;
  deviceName: string;
  page: string;
  activity: string;
  caseId?: string;
  caseTitle?: string;
  meetingId?: string;
  evidenceRef?: string;
  detail?: Record<string, Object>;
  sessionId?: string;
}

/** 组装 POST /presence/update 请求体（可选字段为空时省略；detail 经过脱敏） */
export function buildPresencePayload(input: PresenceInput, nowMs: number): Record<string, Object> {
  const body: Record<string, Object> = {};
  body['device_id'] = trimText(input.deviceId ?? '', 128);
  body['device_name'] = trimText(input.deviceName ?? '', 120);
  body['app'] = PRESENCE_APP;
  body['page'] = normalizePresencePage(input.page);
  body['activity'] = normalizePresenceActivity(input.activity);
  const caseId: string = trimText(input.caseId ?? '', 128);
  if (caseId.length > 0) {
    body['case_id'] = caseId;
  }
  const caseTitle: string = trimText(input.caseTitle ?? '', 160);
  if (caseTitle.length > 0) {
    body['case_title'] = caseTitle;
  }
  const meetingId: string = trimText(input.meetingId ?? '', 128);
  if (meetingId.length > 0) {
    body['meeting_id'] = meetingId;
  }
  const evidenceRef: string = trimText(input.evidenceRef ?? '', 160);
  if (evidenceRef.length > 0) {
    body['evidence_ref'] = evidenceRef;
  }
  const detail: Record<string, Object> = sanitizeDetail(input.detail);
  if (Object.keys(detail).length > 0) {
    body['detail'] = detail;
  }
  body['ts'] = nowMs;
  const sessionId: string = trimText(input.sessionId ?? '', 128);
  if (sessionId.length > 0) {
    body['session_id'] = sessionId;
  }
  return body;
}

// ===== 7 项底部导航（0 会议 / 1 纪要 / 2 思维图 / 3 知识库 / 4 现场 / 5 闻简 / 6 设置，更多=2/3/5） =====
export const NAV_TAB_MEETING: number = 0;
export const NAV_TAB_MINUTES: number = 1;
export const NAV_TAB_MINDMAP: number = 2;
export const NAV_TAB_KNOWLEDGE: number = 3;
export const NAV_TAB_SITE: number = 4;
export const NAV_TAB_AGENT: number = 5;
export const NAV_TAB_SETTINGS: number = 6;

/** intent context.page 中文语义（随 /intent/resolve context.page 上行） */
export function tabToIntentPage(tab: number, segment: string): string {
  if (tab === NAV_TAB_MEETING) { return '会议'; }
  if (tab === NAV_TAB_MINUTES) { return '纪要'; }
  if (tab === NAV_TAB_MINDMAP) { return '思维图'; }
  if (tab === NAV_TAB_KNOWLEDGE) { return '知识库'; }
  if (tab === NAV_TAB_SITE) {
    return segment === 'capture' ? '现场-现场采集' : '现场-三维重建';
  }
  if (tab === NAV_TAB_AGENT) { return '闻简'; }
  if (tab === NAV_TAB_SETTINGS) { return '设置'; }
  return '会议';
}

/** 桌面 presence page 枚举（recon/scan 由现场页分段决定） */
export function tabToPresencePage(tab: number, segment: string): string {
  if (tab === NAV_TAB_MEETING) { return 'meeting'; }
  if (tab === NAV_TAB_MINUTES) { return 'minutes'; }
  if (tab === NAV_TAB_MINDMAP) { return 'more'; }
  if (tab === NAV_TAB_KNOWLEDGE) { return 'knowledge'; }
  if (tab === NAV_TAB_SITE) { return segment === 'capture' ? 'scan' : 'recon'; }
  if (tab === NAV_TAB_AGENT) { return 'agent'; }
  if (tab === NAV_TAB_SETTINGS) { return 'settings'; }
  return 'more';
}

/** 页面切换时的默认活动（会议录制/扫描等运行态由各页 setActivity 覆盖） */
export function tabToPresenceActivity(tab: number, segment: string): string {
  if (tab === NAV_TAB_MEETING) { return 'idle'; }
  if (tab === NAV_TAB_MINUTES) { return 'minutes'; }
  if (tab === NAV_TAB_MINDMAP) { return 'idle'; }
  if (tab === NAV_TAB_KNOWLEDGE) { return 'viewing_knowledge'; }
  if (tab === NAV_TAB_SITE) { return segment === 'capture' ? 'capturing' : 'recon'; }
  if (tab === NAV_TAB_AGENT) { return 'idle'; }
  if (tab === NAV_TAB_SETTINGS) { return 'settings'; }
  return 'idle';
}

// ===== Push 协议解析 =====
export interface PushRef {
  type: string;
  id: string;
  label: string;
}

export interface SuggestedCommand {
  commandId: string;
  params: Record<string, Object>;
}

export interface PushItem {
  id: string;
  deviceId: string;
  caseId: string;
  kind: string;
  title: string;
  body: string;
  ref: PushRef;
  suggestedCommands: SuggestedCommand[];
  priority: number;
  mode: string;
  reasoning: string;
  status: string;
  createdAt: string;
}

export interface PushParseResult {
  ok: boolean;
  pushes: PushItem[];
  serverTime: string;
  error: string;
}

export const PUSH_MAX_ITEMS: number = 50;

function asRec(v: Object | undefined | null): Record<string, Object> | null {
  if (v === undefined || v === null || typeof v !== 'object') {
    return null;
  }
  if (Array.isArray(v)) {
    return null;
  }
  return v as Record<string, Object>;
}

function strField(rec: Record<string, Object>, key: string): string {
  const v: Object = rec[key];
  if (v !== undefined && v !== null && typeof v === 'string') {
    return v as string;
  }
  if (v !== undefined && v !== null && typeof v === 'number') {
    const n: number = v as number;
    if (!isNaN(n) && isFinite(n)) {
      return `${n}`;
    }
  }
  return '';
}

function intField(rec: Record<string, Object>, key: string, def: number): number {
  const v: Object = rec[key];
  if (v !== undefined && v !== null && typeof v === 'number') {
    const n: number = v as number;
    if (!isNaN(n) && isFinite(n)) {
      return n;
    }
  }
  return def;
}

function parseScalarParams(raw: Object | undefined | null): Record<string, Object> {
  const out: Record<string, Object> = {};
  const rec: Record<string, Object> | null = asRec(raw);
  if (rec === null) {
    return out;
  }
  const keys: string[] = Object.keys(rec);
  for (let i: number = 0; i < keys.length && i < 16; i++) {
    const v: Object = rec[keys[i]];
    if (v === undefined || v === null) {
      continue;
    }
    const tv: string = typeof v;
    if (tv === 'string' || tv === 'boolean') {
      out[keys[i]] = v;
    } else if (tv === 'number') {
      const n: number = v as number;
      if (!isNaN(n) && isFinite(n)) {
        out[keys[i]] = n;
      }
    }
  }
  return out;
}

function parseRef(raw: Object | undefined | null): PushRef {
  const rec: Record<string, Object> | null = asRec(raw);
  if (rec === null) {
    return { type: '', id: '', label: '' };
  }
  return {
    type: trimText(strField(rec, 'type'), 32),
    id: trimText(strField(rec, 'id'), 128),
    label: trimText(strField(rec, 'label'), 80)
  };
}

function parseSuggested(raw: Object | undefined | null): SuggestedCommand[] {
  const out: SuggestedCommand[] = [];
  if (raw === undefined || raw === null || !Array.isArray(raw)) {
    return out;
  }
  const arr: Object[] = raw as Object[];
  for (let i: number = 0; i < arr.length && out.length < 4; i++) {
    const rec: Record<string, Object> | null = asRec(arr[i]);
    if (rec === null) {
      continue;
    }
    let cid: string = '';
    const rawCid: Object = rec['commandId'];
    const rawCid2: Object = rec['command_id'];
    if (rawCid !== undefined && rawCid !== null && typeof rawCid === 'string') {
      cid = (rawCid as string).trim();
    } else if (rawCid2 !== undefined && rawCid2 !== null && typeof rawCid2 === 'string') {
      cid = (rawCid2 as string).trim();
    }
    if (cid.length === 0 || cid.length > 128) {
      continue;
    }
    out.push({ commandId: cid, params: parseScalarParams(rec['params']) });
  }
  return out;
}

function parsePushItem(raw: Record<string, Object>): PushItem | null {
  const id: string = trimText(strField(raw, 'id'), 128);
  if (id.length === 0) {
    return null;
  }
  let kind: string = trimText(strField(raw, 'kind'), 16);
  if (PUSH_KINDS.indexOf(kind) < 0) {
    kind = 'info';
  }
  let priority: number = intField(raw, 'priority', 3);
  priority = Math.round(priority);
  if (priority < 1) { priority = 1; }
  if (priority > 5) { priority = 5; }
  let mode: string = trimText(strField(raw, 'mode'), 16);
  if (mode !== 'llm' && mode !== 'fallback') {
    mode = 'fallback';
  }
  return {
    id: id,
    deviceId: trimText(strField(raw, 'device_id'), 128),
    caseId: trimText(strField(raw, 'case_id'), 128),
    kind: kind,
    title: trimText(strField(raw, 'title'), 160),
    body: trimText(strField(raw, 'body'), 600),
    ref: parseRef(raw['ref']),
    suggestedCommands: parseSuggested(raw['suggested_commands']),
    priority: priority,
    mode: mode,
    reasoning: trimText(strField(raw, 'reasoning'), 300),
    status: trimText(strField(raw, 'status'), 32),
    createdAt: trimText(strField(raw, 'created_at'), 64)
  };
}

/** 解析 GET /presence/push 响应（严格类型校验，畸形条目跳过，不崩溃） */
export function parsePushResponse(status: number, body: string): PushParseResult {
  let rec: Record<string, Object> | null = null;
  try {
    rec = asRec(JSON.parse(body) as Object);
  } catch (e) {
    rec = null;
  }
  if (rec === null) {
    return {
      ok: false, pushes: [], serverTime: '',
      error: status === 200 ? '推送响应不是合法 JSON' : `HTTP ${status}`
    };
  }
  if (rec['ok'] !== true) {
    let msg: string = strField(rec, 'message');
    if (msg.length === 0) {
      msg = strField(rec, 'error');
    }
    return { ok: false, pushes: [], serverTime: '', error: msg.length > 0 ? msg : `HTTP ${status}` };
  }
  if (status !== 200) {
    return { ok: false, pushes: [], serverTime: '', error: `HTTP ${status}` };
  }
  const rawPushes: Object = rec['pushes'];
  if (rawPushes === undefined || rawPushes === null) {
    return { ok: true, pushes: [], serverTime: strField(rec, 'server_time'), error: '' };
  }
  if (!Array.isArray(rawPushes)) {
    return { ok: false, pushes: [], serverTime: '', error: 'pushes 必须为数组' };
  }
  const arr: Object[] = rawPushes as Object[];
  const pushes: PushItem[] = [];
  for (let i: number = 0; i < arr.length && pushes.length < PUSH_MAX_ITEMS; i++) {
    const item: Record<string, Object> | null = asRec(arr[i]);
    if (item === null) {
      continue;
    }
    const parsed: PushItem | null = parsePushItem(item);
    if (parsed !== null) {
      pushes.push(parsed);
    }
  }
  return { ok: true, pushes: pushes, serverTime: strField(rec, 'server_time'), error: '' };
}

/** 计算下一次拉取游标：优先使用推送 id，否则退回 created_at */
export function nextPushSince(current: string, pushes: PushItem[]): string {
  let cursor: string = current ?? '';
  for (let i: number = 0; i < pushes.length; i++) {
    const p: PushItem = pushes[i];
    if (p.createdAt.length > 0) {
      cursor = p.createdAt;
    }
    if (p.id.length > 0) {
      cursor = p.id;
    }
  }
  return cursor;
}

export interface AckBody {
  device_id: string;
  ids: string[];
  action: string;
}

export function buildAckBody(deviceId: string, ids: string[], action: string): Record<string, Object> {
  const clean: string[] = [];
  for (let i: number = 0; i < ids.length && clean.length < 50; i++) {
    const id: string = (ids[i] ?? '').trim();
    if (id.length > 0 && clean.indexOf(id) < 0) {
      clean.push(id);
    }
  }
  const body: Record<string, Object> = {};
  body['device_id'] = (deviceId ?? '').trim();
  body['ids'] = clean;
  body['action'] = action === 'dismissed' ? 'dismissed' : 'read';
  return body;
}

export function pushPriorityColor(priority: number): string {
  if (priority >= 5) { return '#EF4444'; }
  if (priority === 4) { return '#F59E0B'; }
  if (priority === 3) { return '#2F6BFF'; }
  if (priority === 2) { return '#94A3B8'; }
  return '#CBD5E1';
}

export interface PushUiSettings {
  enabled: boolean;
  dnd: boolean;
}

export function shouldPollPush(settings: PushUiSettings, foreground: boolean): boolean {
  return settings.enabled && foreground;
}

/**
 * 推送未读/横幅状态机（纯逻辑，可由 Node 离线测试）：
 * - 活跃活动（录制/三维扫描/协同扫描/采集）中 priority<4 仅累计角标（held），不弹横幅；
 * - priority>=4 同一时间仅一条可关闭细横幅（不阻塞操作）；
 * - 勿扰（dnd）只累计角标不显示横幅；
 * - 离开活跃状态后，被暂存的低优先级提示可合成一条横幅提示。
 */
export class PushInbox {
  private items: PushItem[] = [];
  private seen: Set<string> = new Set();
  private handled: Set<string> = new Set();
  private held: Set<string> = new Set();
  private banner: PushItem | null = null;

  /** 返回 true 表示横幅发生更新 */
  ingest(pushes: PushItem[], activity: string, dnd: boolean): boolean {
    const active: boolean = isActiveActivity(activity);
    let changed: boolean = false;
    for (let i: number = 0; i < pushes.length; i++) {
      const p: PushItem = pushes[i];
      if (p.id.length === 0 || this.seen.has(p.id) || this.handled.has(p.id)) {
        continue;
      }
      this.seen.add(p.id);
      this.items.push(p);
      if (dnd) {
        continue;
      }
      if (active && p.priority < 4) {
        this.held.add(p.id);
        continue;
      }
      if (p.priority >= 4 && this.banner === null) {
        this.banner = p;
        changed = true;
      }
    }
    return changed;
  }

  /** 活动变化：离开活跃状态后展示暂存的低优先级提示（仅一条横幅） */
  onActivityChanged(activity: string, dnd: boolean): boolean {
    if (dnd || isActiveActivity(activity) || this.held.size === 0 || this.banner !== null) {
      return false;
    }
    let picked: PushItem | null = null;
    for (let i: number = 0; i < this.items.length; i++) {
      const p: PushItem = this.items[i];
      if (!this.held.has(p.id)) {
        continue;
      }
      if (picked === null || p.priority > picked.priority) {
        picked = p;
      }
    }
    this.held.clear();
    if (picked === null) {
      return false;
    }
    this.banner = picked;
    return true;
  }

  ack(id: string, action: string): void {
    const clean: string = (id ?? '').trim();
    if (clean.length === 0) {
      return;
    }
    this.handled.add(clean);
    this.held.delete(clean);
    const kept: PushItem[] = [];
    for (let i: number = 0; i < this.items.length; i++) {
      if (this.items[i].id !== clean) {
        kept.push(this.items[i]);
      }
    }
    this.items = kept;
    if (this.banner !== null && this.banner.id === clean) {
      this.banner = null;
    }
  }

  dismissBanner(): void {
    this.banner = null;
  }

  unreadCount(): number {
    return this.items.length;
  }

  heldCount(): number {
    return this.held.size;
  }

  list(): PushItem[] {
    const copy: PushItem[] = [];
    for (let i: number = 0; i < this.items.length; i++) {
      copy.push(this.items[i]);
    }
    return copy;
  }

  getBanner(): PushItem | null {
    return this.banner;
  }

  reset(): void {
    this.items = [];
    this.seen = new Set<string>();
    this.handled = new Set<string>();
    this.held = new Set<string>();
    this.banner = null;
  }
}
