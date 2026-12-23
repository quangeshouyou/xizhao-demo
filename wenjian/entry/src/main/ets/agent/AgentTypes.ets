// 闻简 · 桌面犀照 Agent 直连类型与通用工具。
// 所有数据均来自真实后端响应；网络/服务不可用时只显示真实错误，不生成任何本地模拟内容。
export const DEFAULT_AGENT_BASE_URL: string = 'http://192.168.200.18:8766';
export const AGENT_EVENTS_INTERVAL_MS: number = 1000;
export const AGENT_MAX_EVENTS: number = 60;
export const AGENT_MAX_IMAGE_BYTES: number = 20 * 1024 * 1024;
/** 未配置同步令牌时的统一错误码与可操作提示（除 /ping 外一律快速失败，不发网络请求） */
export const AGENT_TOKEN_REQUIRED_CODE: string = 'AGENT_TOKEN_REQUIRED';
export const AGENT_TOKEN_REQUIRED_MESSAGE: string =
  '未配置桌面同步令牌：请在 设置→同步与令牌 中填写犀照桌面端的 X-Sync-Token（桌面犀照「设置」可查看）';
/** 事件轮询连续失败时的指数退避序列（1.5s → 3s → 6s → 12s → 15s 上限），成功即恢复 1s */
export const AGENT_POLL_BACKOFF_MS: number[] = [1500, 3000, 6000, 12000, 15000];
/** 文件入库服务默认端口：沿用 agent_base_url 的 host */
export const AGENT_INGEST_PORT: number = 8767;
/** 后端 /ingest/file 的单文件上限 */
export const AGENT_MAX_INGEST_BYTES: number = 200 * 1024 * 1024;

/** 后端 /ingest/file 与 /ingest/list、/ingest/file?id= 返回的入库文件 */
export interface AgentIngestFile {
  id: string;
  kind: string;
  title: string;
  summary: string;
  text: string;
  meta: string;
  path: string;
  caseId: string;
  linkedModule: string;
  linkedId: string;
  linkedObject: string;
  status: string;
  error: string;
  createdAt: string;
  sizeBytes: number;
}

/** 由 Agent 基础地址推导入库地址：保留协议与 host，端口固定为 8767 */
export function agentDeriveIngestBaseUrl(agentBaseUrl: string): string {
  const raw: string = agentBaseUrl.trim();
  if (raw.length === 0) {
    return '';
  }
  let scheme: string = 'http://';
  let rest: string = raw;
  const schemeIdx: number = raw.indexOf('://');
  if (schemeIdx > 0) {
    scheme = raw.substring(0, schemeIdx + 3);
    rest = raw.substring(schemeIdx + 3);
  }
  let end: number = rest.length;
  for (let i: number = 0; i < rest.length; i++) {
    const ch: string = rest.charAt(i);
    if (ch === '/' || ch === '?' || ch === '#') {
      end = i;
      break;
    }
  }
  let hostPort: string = rest.substring(0, end);
  const at: number = hostPort.lastIndexOf('@');
  if (at >= 0) {
    hostPort = hostPort.substring(at + 1);
  }
  let host: string = hostPort;
  if (hostPort.startsWith('[')) {
    const close: number = hostPort.indexOf(']');
    if (close >= 0) {
      host = hostPort.substring(0, close + 1);
    }
  } else {
    const colon: number = hostPort.indexOf(':');
    if (colon >= 0) {
      host = hostPort.substring(0, colon);
    }
  }
  if (host.length === 0) {
    return '';
  }
  return `${scheme}${host}:${AGENT_INGEST_PORT}`;
}

/** 入库分类关联模块 -> 中文标签（未知值原样展示，不猜测） */
export function agentLinkedModuleLabel(module: string): string {
  const m: string = module.trim().toLowerCase();
  if (m === 'evidence') {
    return '证据';
  }
  if (m === 'document' || m === 'doc') {
    return '文书';
  }
  if (m === 'person' || m === 'people') {
    return '人员';
  }
  if (m === 'property' || m === 'asset') {
    return '财物';
  }
  if (m === 'meeting') {
    return '会议';
  }
  return module.length > 0 ? module : '未关联';
}

/** 字节数 -> 可读大小 */
export function agentFormatBytes(bytes: number): string {
  if (bytes < 0 || isNaN(bytes)) {
    return '-';
  }
  if (bytes < 1024) {
    return `${bytes} B`;
  }
  if (bytes < 1024 * 1024) {
    return `${(bytes / 1024).toFixed(1)} KB`;
  }
  if (bytes < 1024 * 1024 * 1024) {
    return `${(bytes / 1024 / 1024).toFixed(2)} MB`;
  }
  return `${(bytes / 1024 / 1024 / 1024).toFixed(2)} GB`;
}

/** 基础地址与可选同步令牌 */
export interface AgentConfig {
  baseUrl: string;
  token: string;
}

/** 一条聊天消息（本地 UI 状态，不持久化） */
export interface AgentChatMessage {
  id: number;
  /** user / agent / error / system */
  role: string;
  text: string;
  ts: number;
}

/** 后端推送的实时事件 */
export interface AgentEvent {
  seq: number;
  type: string;
  payload: Object | null;
  createdAt: string;
}

/** /cases 返回的案件摘要 */
export interface AgentCase {
  id: string;
  caseNo: string;
  title: string;
  status: string;
}

/** 案件概要中的一行真实字段 */
export interface AgentField {
  label: string;
  value: string;
}

export interface AgentCaseOverview {
  ok: boolean;
  fields: AgentField[];
}

/** /scene/annotations 返回的一条标注摘要 */
export interface AgentAnnotation {
  key: string;
  text: string;
}

export interface AgentPing {
  ok: boolean;
  detail: string;
}

/** 带错误码的可读错误 */
export class AgentError extends Error {
  code: string;

  constructor(code: string, message: string) {
    super(message);
    this.code = code;
    this.name = 'AgentError';
  }
}

/** 安全地读取 JSON 对象中的字符串字段 */
export function agentGetString(obj: Record<string, Object>, key: string): string {
  const v: Object = obj[key];
  if (typeof v === 'string') {
    return v as string;
  }
  return '';
}

/** 依次尝试多个候选字段名，返回第一个非空字符串 */
export function agentFirstString(obj: Record<string, Object>, keys: string[]): string {
  for (const k of keys) {
    const v: string = agentGetString(obj, k);
    if (v.length > 0) {
      return v;
    }
  }
  return '';
}

/** 把任意 JSON 值转为可读文本 */
export function agentValueText(v: Object, max: number = 220): string {
  if (v === null || v === undefined) {
    return '-';
  }
  if (typeof v === 'string') {
    const s: string = (v as string).trim();
    if (s.length === 0) {
      return '-';
    }
    return s.length > max ? `${s.substring(0, max)}…` : s;
  }
  if (typeof v === 'number') {
    return `${v as number}`;
  }
  if (typeof v === 'boolean') {
    return (v as boolean) ? '是' : '否';
  }
  if (Array.isArray(v)) {
    const arr: Object[] = v as Object[];
    if (arr.length === 0) {
      return '（空）';
    }
    const parts: string[] = [];
    for (let i: number = 0; i < arr.length && i < 3; i++) {
      parts.push(agentValueText(arr[i], 60));
    }
    const tail: string = arr.length > 3 ? ` 等 ${arr.length} 项` : '';
    return `${parts.join('；')}${tail}`;
  }
  try {
    const s: string = JSON.stringify(v);
    if (s === undefined || s.length === 0) {
      return '-';
    }
    return s.length > max ? `${s.substring(0, max)}…` : s;
  } catch (e) {
    return '-';
  }
}

/** 把 JSON 或纯文本错误体转成后端 message */
export function agentBackendMessage(text: string): string {
  const t: string = text.trim();
  if (t.length === 0) {
    return '';
  }
  try {
    const obj: Record<string, Object> = JSON.parse(t) as Record<string, Object>;
    let m: string = agentGetString(obj, 'message');
    if (m.length === 0) {
      // 优先解析 file.error / file.message（入库接口 500 时把真实原因放在 file 对象里）
      const fileObj: Object = obj['file'];
      if (typeof fileObj === 'object' && fileObj !== null && !Array.isArray(fileObj)) {
        const fr: Record<string, Object> = fileObj as Record<string, Object>;
        m = agentGetString(fr, 'error');
        if (m.length === 0) {
          const fe: Object = fr['error'];
          if (typeof fe === 'object' && fe !== null && !Array.isArray(fe)) {
            m = agentGetString(fe as Record<string, Object>, 'message');
          }
        }
        if (m.length === 0) {
          m = agentGetString(fr, 'message');
        }
      }
    }
    if (m.length === 0) {
      m = agentGetString(obj, 'detail');
    }
    if (m.length === 0) {
      const err: Object = obj['error'];
      if (typeof err === 'string') {
        m = err as string;
      } else if (typeof err === 'object' && err !== null) {
        m = agentGetString(err as Record<string, Object>, 'message');
      }
    }
    if (m.length > 0) {
      return m.substring(0, 300);
    }
  } catch (e) {
    // 非 JSON 错误体，按纯文本处理
  }
  return t.substring(0, 300);
}

/** HTTP 状态码 -> 可读中文错误（401/429 给出可操作指引，说明原因） */
export function agentHttpMessage(code: number, detail: string): string {
  const tail: string = detail.length > 0 ? `：${detail}` : '';
  if (code === 400) {
    return `请求参数被服务拒绝（HTTP 400）${tail}`;
  }
  if (code === 401) {
    if (detail.length > 0) {
      return `服务鉴权失败（HTTP 401）：${detail}`;
    }
    return '服务鉴权失败（HTTP 401）：请在 设置→同步与令牌 填写与桌面犀照一致的 X-Sync-Token（或核对是否已配置）';
  }
  if (code === 403) {
    return `服务拒绝访问（HTTP 403）${tail}`;
  }
  if (code === 404) {
    return `服务或接口不存在（HTTP 404），请检查基础地址${tail}`;
  }
  if (code === 429) {
    return `服务限流（HTTP 429）：认证失败次数过多，请稍后重试（若令牌填写错误请核对 设置→同步与令牌 中的 X-Sync-Token）${tail}`;
  }
  if (code === 503) {
    return `服务暂不可用（HTTP 503）${tail}`;
  }
  if (code >= 500) {
    return `服务端错误（HTTP ${code}）${tail}`;
  }
  return `请求失败（HTTP ${code}）${tail}`;
}

/** 安全地把 catch 内容转成可读文本 */
export function agentErrorMessage(e: Object): string {
  if (e instanceof AgentError) {
    return e.message;
  }
  if (e instanceof Error) {
    const msg: string = e.message;
    return msg.length > 0 ? msg : '未知错误';
  }
  try {
    const s: string = JSON.stringify(e);
    return s.length > 0 ? s : '未知错误';
  } catch (err) {
    return '未知错误';
  }
}

/** 事件类型中文标签 */
export function agentEventLabel(type: string): string {
  const t: string = type.toLowerCase();
  if (t.indexOf('file.ingested') >= 0 || t.indexOf('ingest.') >= 0) {
    return '文件入库';
  }
  if (t.indexOf('recon.synced') >= 0) {
    return '重建同步';
  }
  if (t.indexOf('scene.annotation') >= 0) {
    return '现场标注';
  }
  if (t.indexOf('agent.reply') >= 0) {
    return 'Agent 回复';
  }
  if (t.indexOf('case.') >= 0) {
    return '案件事件';
  }
  if (t.indexOf('vision.') >= 0) {
    return '视觉分析';
  }
  if (t.indexOf('evidence.') >= 0) {
    return '证据事件';
  }
  return type.length > 0 ? type : '事件';
}

/** 事件负载摘要：优先常见可读字段，绝不编造 */
export function agentEventSummary(ev: AgentEvent): string {
  const payload: Object | null = ev.payload;
  if (payload === null) {
    return '（无负载）';
  }
  if (typeof payload === 'string') {
    return agentValueText(payload as string, 160);
  }
  if (typeof payload === 'number' || typeof payload === 'boolean') {
    return agentValueText(payload, 160);
  }
  if (Array.isArray(payload)) {
    return agentValueText(payload, 160);
  }
  const rec: Record<string, Object> = payload as Record<string, Object>;
  const keys: string[] = [
    'text', 'message', 'reply', 'summary', 'title', 'name',
    'case_no', 'case_id', 'status', 'evidence_id', 'annotation', 'content'
  ];
  const hit: string = agentFirstString(rec, keys);
  if (hit.length > 0) {
    return agentValueText(hit, 160);
  }
  return agentValueText(rec, 160);
}

/** created_at（ISO 字符串或秒/毫秒时间戳）-> HH:mm:ss */
export function agentFormatTime(raw: string): string {
  const s: string = raw.trim();
  if (s.length === 0) {
    return '';
  }
  let ts: number = NaN;
  const numeric: boolean = s.length > 0 && s.indexOf('-') < 0 && s.indexOf(':') < 0 && s.indexOf('T') < 0;
  if (numeric) {
    ts = Number(s);
    if (!isNaN(ts) && ts > 0 && ts < 100000000000) {
      ts = ts * 1000;
    }
  } else {
    ts = Date.parse(s);
  }
  if (isNaN(ts) || ts <= 0) {
    return s.length > 24 ? s.substring(0, 24) : s;
  }
  const d: Date = new Date(ts);
  const pad = (n: number): string => n < 10 ? `0${n}` : `${n}`;
  return `${pad(d.getHours())}:${pad(d.getMinutes())}:${pad(d.getSeconds())}`;
}

/** 案件概要字段的中文标签 */
export function agentFieldLabel(key: string): string {
  if (key === 'case_no') {
    return '案件编号';
  }
  if (key === 'title') {
    return '案件名称';
  }
  if (key === 'status') {
    return '办理状态';
  }
  if (key === 'case_id' || key === 'id') {
    return '案件 ID';
  }
  if (key === 'evidence_count') {
    return '证据数量';
  }
  if (key === 'event_count' || key === 'timeline_count') {
    return '事件数量';
  }
  if (key === 'annotation_count') {
    return '场景标注数';
  }
  if (key === 'person_count') {
    return '关联人员数';
  }
  if (key === 'created_at') {
    return '创建时间';
  }
  if (key === 'updated_at') {
    return '更新时间';
  }
  if (key === 'description' || key === 'summary') {
    return '概要';
  }
  if (key === 'owner' || key === 'assignee') {
    return '负责人';
  }
  return key;
}

/** /agent/memory 返回的一条记忆 */
export interface AgentMemoryItem {
  id: string;
  caseId: string;
  kind: string;
  title: string;
  content: string;
  tags: string[];
  importance: number;
  source: string;
  createdAt: string;
}

/** GET /agent/memory 结果 */
export interface AgentMemoryList {
  items: AgentMemoryItem[];
  total: number;
}

/** /agent/reflect 单轮反思 */
export interface AgentReflectIteration {
  iter: number;
  critique: string;
  revised: string;
}

/** POST /agent/reflect 结果（llm=false 表示后端未配置可用大模型，不伪造结果） */
export interface AgentReflectResult {
  llm: boolean;
  reflections: AgentReflectIteration[];
  final: string;
  error: string;
}

/** /agent/guard/check 发现项 */
export interface AgentGuardFinding {
  rule: string;
  severity: string;
  message: string;
}

/** POST /agent/guard/check 结果：action 为 allow / flag / block */
export interface AgentGuardResult {
  action: string;
  findings: AgentGuardFinding[];
}

/** 记忆类型中文标签（未知值原样展示，不猜测） */
export function agentMemoryKindLabel(kind: string): string {
  const k: string = kind.trim().toLowerCase();
  if (k === 'semantic') {
    return '语义';
  }
  if (k === 'episodic') {
    return '情景';
  }
  if (k === 'procedural') {
    return '程序';
  }
  if (k === 'working') {
    return '工作';
  }
  return kind.length > 0 ? kind : '未分类';
}

/** GET /agent/todos 返回的一条任务（桌面 Agent 任务清单） */
export interface AgentTodo {
  id: string;
  caseId: string;
  runId: string;
  agent: string;
  title: string;
  status: string;
  priority: number;
  createdAt: string;
  updatedAt: string;
}

/** 待办状态中文标签（未知值原样展示，不猜测） */
export function agentTodoStatusLabel(status: string): string {
  const s: string = status.trim().toLowerCase();
  if (s === 'doing') {
    return '进行中';
  }
  if (s === 'pending') {
    return '待处理';
  }
  if (s === 'blocked') {
    return '受阻';
  }
  if (s === 'done') {
    return '已完成';
  }
  return status.length > 0 ? status : '待处理';
}

/** 待办优先级中文标签（后端 0-9，数值越小越优先） */
export function agentTodoPriorityLabel(priority: number): string {
  if (priority <= 0) {
    return 'P0 紧急';
  }
  if (priority === 1) {
    return 'P1 高';
  }
  if (priority === 2) {
    return 'P2 中';
  }
  if (priority >= 3) {
    return `P${priority}`;
  }
  return '';
}

/** 待办是否仍未完成（pending/doing/blocked） */
export function agentTodoIsOpen(status: string): boolean {
  return status.trim().toLowerCase() !== 'done';
}

/** created_at（ISO 字符串或秒/毫秒时间戳）-> MM-DD HH:mm（解析失败原样截断展示） */
export function agentFormatDateTime(raw: string): string {
  const s: string = raw.trim();
  if (s.length === 0) {
    return '';
  }
  let ts: number = NaN;
  const numeric: boolean = s.indexOf('-') < 0 && s.indexOf(':') < 0 && s.indexOf('T') < 0;
  if (numeric) {
    ts = Number(s);
    if (!isNaN(ts) && ts > 0 && ts < 100000000000) {
      ts = ts * 1000;
    }
  } else {
    ts = Date.parse(s);
  }
  if (isNaN(ts) || ts <= 0) {
    return s.length > 20 ? s.substring(0, 20) : s;
  }
  const d: Date = new Date(ts);
  const pad = (n: number): string => n < 10 ? `0${n}` : `${n}`;
  return `${pad(d.getMonth() + 1)}-${pad(d.getDate())} ${pad(d.getHours())}:${pad(d.getMinutes())}`;
}
