// 多人任务卡纯逻辑（无 @kit 依赖，可离线 Node 转译自测）：
// 任务卡模型、状态机（pending/doing/done）、校验、持久化 JSON、
// 桌面下发任务解析与合并（GET /capture/tasks?case_id= 返回数据，不造假）。

export const TASK_PRIORITIES: string[] = ['high', 'medium', 'low'];
export const TASK_STATUSES: string[] = ['pending', 'doing', 'done'];
export const TASK_STORE_SCHEMA: string = 'xizhao_taskcards/v1';

export interface TaskCard {
  id: string;
  task_id: string;
  case_id: string;
  title: string;
  description: string;
  priority: string;
  status: string;
  capture_type: string;
  due_at: number;
  source: string;
  created_at: number;
  updated_at: number;
  linked_capture_ids: string[];
}

export interface TaskTransitionResult {
  ok: boolean;
  card: TaskCard | null;
  error: string;
}

export interface TaskStoreParse {
  ok: boolean;
  tasks: TaskCard[];
  error: string;
}

export interface DesktopTasksParse {
  ok: boolean;
  tasks: TaskCard[];
  error: string;
}

export interface TaskStats {
  total: number;
  pending: number;
  doing: number;
  done: number;
}

function cloneCard(c: TaskCard): TaskCard {
  return {
    id: c.id, task_id: c.task_id, case_id: c.case_id, title: c.title,
    description: c.description, priority: c.priority, status: c.status,
    capture_type: c.capture_type, due_at: c.due_at, source: c.source,
    created_at: c.created_at, updated_at: c.updated_at,
    linked_capture_ids: c.linked_capture_ids !== undefined ? c.linked_capture_ids.slice() : []
  };
}

export function isValidPriority(p: string): boolean {
  return TASK_PRIORITIES.indexOf(p) >= 0;
}

export function isValidStatus(s: string): boolean {
  return TASK_STATUSES.indexOf(s) >= 0;
}

export function normalizePriority(raw: string): string {
  const t: string = (raw ?? '').trim().toLowerCase();
  if (t === 'high' || t === 'urgent' || t === 'p1' || t === '高' || t === '紧急' || t === '重要') {
    return 'high';
  }
  if (t === 'low' || t === 'p3' || t === '低') {
    return 'low';
  }
  return 'medium';
}

export function normalizeStatus(raw: string): string {
  const t: string = (raw ?? '').trim().toLowerCase();
  if (t === 'doing' || t === 'in_progress' || t === 'inprogress' || t === 'progress' ||
    t === '进行中' || t === '处理中') {
    return 'doing';
  }
  if (t === 'done' || t === 'completed' || t === 'complete' || t === 'finished' ||
    t === '已完成' || t === '完成') {
    return 'done';
  }
  return 'pending';
}

export function priorityLabel(p: string): string {
  if (p === 'high') {
    return '高';
  }
  if (p === 'low') {
    return '低';
  }
  return '中';
}

export function statusLabel(s: string): string {
  if (s === 'doing') {
    return '进行中';
  }
  if (s === 'done') {
    return '已完成';
  }
  return '待办';
}

/** 状态机：pending → doing | done；doing → done | pending；done → pending（重新打开） */
export function canTransition(from: string, to: string): boolean {
  if (!isValidStatus(from) || !isValidStatus(to) || from === to) {
    return false;
  }
  if (from === 'pending') {
    return to === 'doing' || to === 'done';
  }
  if (from === 'doing') {
    return to === 'done' || to === 'pending';
  }
  if (from === 'done') {
    return to === 'pending';
  }
  return false;
}

/** 主操作下一步：pending→doing→done→pending */
export function nextStatus(status: string): string {
  if (status === 'pending') {
    return 'doing';
  }
  if (status === 'doing') {
    return 'done';
  }
  return 'pending';
}

export function nextActionLabel(status: string): string {
  if (status === 'pending') {
    return '开始';
  }
  if (status === 'doing') {
    return '完成';
  }
  return '重新打开';
}

export function newTaskCardId(now: number, rand: number): string {
  return `tc_${now}_${Math.abs(Math.floor(rand)) % 1000000}`;
}

export function validateTaskCard(card: TaskCard): string[] {
  const errors: string[] = [];
  if (card === undefined || card === null) {
    errors.push('任务卡为空');
    return errors;
  }
  if (card.id === undefined || card.id.length === 0) {
    errors.push('缺少任务 id');
  }
  if (card.task_id === undefined || card.task_id.length === 0) {
    errors.push('缺少 task_id');
  }
  if (card.title === undefined || card.title.trim().length === 0) {
    errors.push('标题不能为空');
  } else if (card.title.length > 200) {
    errors.push('标题过长（最多 200 字）');
  }
  if (!isValidPriority(card.priority)) {
    errors.push('优先级非法');
  }
  if (!isValidStatus(card.status)) {
    errors.push('状态非法');
  }
  if (card.due_at !== undefined && (!isFinite(card.due_at) || card.due_at < 0)) {
    errors.push('截止时间非法');
  }
  if (card.capture_type === undefined) {
    errors.push('缺少 capture_type');
  }
  return errors;
}

export function createTaskCard(caseId: string, title: string, description: string, priority: string,
  captureType: string, dueAt: number, now: number, seed: number): TaskCard {
  const id: string = newTaskCardId(now, seed);
  return {
    id: id,
    task_id: id,
    case_id: (caseId ?? '').trim(),
    title: (title ?? '').trim(),
    description: (description ?? '').trim(),
    priority: normalizePriority(priority),
    status: 'pending',
    capture_type: (captureType ?? '').trim(),
    due_at: dueAt > 0 && isFinite(dueAt) ? dueAt : 0,
    source: 'local',
    created_at: now,
    updated_at: now,
    linked_capture_ids: []
  };
}

export function transitionTask(card: TaskCard, to: string, now: number): TaskTransitionResult {
  if (card === undefined || card === null) {
    return { ok: false, card: null, error: '任务卡为空' };
  }
  if (!canTransition(card.status, to)) {
    return { ok: false, card: null, error: `非法状态流转：${card.status} → ${to}` };
  }
  const next: TaskCard = cloneCard(card);
  next.status = to;
  next.updated_at = now;
  return { ok: true, card: next, error: '' };
}

export function addLinkedCapture(task: TaskCard, captureId: string, now: number): TaskCard {
  const next: TaskCard = cloneCard(task);
  const list: string[] = next.linked_capture_ids;
  if (captureId !== undefined && captureId.length > 0 && list.indexOf(captureId) < 0) {
    list.push(captureId);
  }
  next.linked_capture_ids = list;
  next.updated_at = now;
  return next;
}

export function taskMetaForCapture(task: TaskCard): Record<string, Object> {
  const tid: string = task.task_id !== undefined && task.task_id.length > 0 ? task.task_id : task.id;
  const out: Record<string, Object> = {
    'task_id': tid,
    'task_title': task.title,
    'task_status': task.status
  };
  return out;
}

export function pad2(n: number): string {
  return n < 10 ? `0${n}` : `${n}`;
}

/** 解析截止日期文本：支持 YYYY-MM-DD / YYYY/MM/DD；空串返回 0；非法返回 -1 */
export function parseDueDate(text: string): number {
  const t: string = (text ?? '').trim();
  if (t.length === 0) {
    return 0;
  }
  const m: RegExpMatchArray | null = t.match(/^(\d{4})[-/](\d{1,2})[-/](\d{1,2})$/);
  if (m === null) {
    return -1;
  }
  const y: number = Number(m[1]);
  const mo: number = Number(m[2]);
  const d: number = Number(m[3]);
  if (y < 2000 || y > 2100 || mo < 1 || mo > 12 || d < 1 || d > 31) {
    return -1;
  }
  const dt: Date = new Date(y, mo - 1, d, 23, 59, 59, 0);
  if (dt.getFullYear() !== y || dt.getMonth() !== mo - 1 || dt.getDate() !== d) {
    return -1;
  }
  return dt.getTime();
}

export function formatDueDate(ms: number): string {
  if (!isFinite(ms) || ms <= 0) {
    return '';
  }
  const d: Date = new Date(ms);
  return `${d.getFullYear()}-${pad2(d.getMonth() + 1)}-${pad2(d.getDate())}`;
}

export function isTaskOverdue(card: TaskCard, now: number): boolean {
  return card.due_at > 0 && card.status !== 'done' && card.due_at < now;
}

export function taskStats(cards: TaskCard[]): TaskStats {
  let pending: number = 0;
  let doing: number = 0;
  let done: number = 0;
  for (const c of cards) {
    if (c.status === 'doing') {
      doing++;
    } else if (c.status === 'done') {
      done++;
    } else {
      pending++;
    }
  }
  return { total: cards.length, pending: pending, doing: doing, done: done };
}

function priorityRank(p: string): number {
  if (p === 'high') {
    return 0;
  }
  if (p === 'medium') {
    return 1;
  }
  return 2;
}

function statusRank(s: string): number {
  if (s === 'doing') {
    return 0;
  }
  if (s === 'pending') {
    return 1;
  }
  return 2;
}

/** 排序：进行中 > 待办 > 已完成；同状态按优先级高→低；再按截止时间早→晚 */
export function sortTasks(cards: TaskCard[]): TaskCard[] {
  const out: TaskCard[] = cards.slice();
  out.sort((a: TaskCard, b: TaskCard): number => {
    const sa: number = statusRank(a.status);
    const sb: number = statusRank(b.status);
    if (sa !== sb) {
      return sa - sb;
    }
    const pa: number = priorityRank(a.priority);
    const pb: number = priorityRank(b.priority);
    if (pa !== pb) {
      return pa - pb;
    }
    const da: number = a.due_at > 0 ? a.due_at : Number.MAX_SAFE_INTEGER;
    const db: number = b.due_at > 0 ? b.due_at : Number.MAX_SAFE_INTEGER;
    if (da !== db) {
      return da - db;
    }
    return a.created_at - b.created_at;
  });
  return out;
}

/** 当前任务摘要（Presence detail / 任务卡页头） */
export function taskSummary(cards: TaskCard[], now: number): string {
  if (cards.length === 0) {
    return '暂无任务卡';
  }
  const st: TaskStats = taskStats(cards);
  let focus: TaskCard | null = null;
  const sorted: TaskCard[] = sortTasks(cards);
  for (const c of sorted) {
    if (c.status === 'doing') {
      focus = c;
      break;
    }
  }
  if (focus === null) {
    for (const c of sorted) {
      if (c.status === 'pending') {
        focus = c;
        break;
      }
    }
  }
  if (focus === null) {
    focus = sorted[0];
  }
  const over: boolean = isTaskOverdue(focus, now);
  return `进行中 ${st.doing} · 待办 ${st.pending} · 已完成 ${st.done}｜当前：${focus.title}（${statusLabel(focus.status)}${over ? '，已逾期' : ''}）`;
}

export function serializeTaskStore(caseId: string, cards: TaskCard[], now: number): string {
  const obj: Record<string, Object> = {
    'schema': TASK_STORE_SCHEMA,
    'case_id': caseId,
    'updated_at': now,
    'tasks': cards
  };
  return JSON.stringify(obj);
}

function coerceTask(raw: Record<string, Object>, caseId: string, now: number, defaultSource: string): TaskCard | null {
  const title: Object | undefined = raw['title'];
  if (typeof title !== 'string' || (title as string).trim().length === 0) {
    return null;
  }
  const idRaw: Object | undefined = raw['id'];
  const taskIdRaw: Object | undefined = raw['task_id'];
  const id: string = typeof idRaw === 'string' && (idRaw as string).length > 0
    ? idRaw as string : (typeof taskIdRaw === 'string' && (taskIdRaw as string).length > 0
      ? taskIdRaw as string : newTaskCardId(now, Math.floor(Math.random() * 1000000)));
  const taskId: string = typeof taskIdRaw === 'string' && (taskIdRaw as string).length > 0
    ? taskIdRaw as string : id;
  const descRaw: Object | undefined = raw['description'];
  const desc: string = typeof descRaw === 'string' ? descRaw as string
    : (typeof raw['desc'] === 'string' ? raw['desc'] as string : '');
  const prRaw: Object | undefined = raw['priority'];
  const priority: string = normalizePriority(typeof prRaw === 'string' ? prRaw as string : 'medium');
  const stRaw: Object | undefined = raw['status'];
  const status: string = normalizeStatus(typeof stRaw === 'string' ? stRaw as string : 'pending');
  const ctRaw: Object | undefined = raw['capture_type'];
  const ctRaw2: Object | undefined = raw['captureType'];
  const captureType: string = typeof ctRaw === 'string' ? ctRaw as string
    : (typeof ctRaw2 === 'string' ? ctRaw2 as string : '');
  let due: number = 0;
  const dueRaw: Object | undefined = raw['due_at'];
  const dueRaw2: Object | undefined = raw['dueAt'];
  const dueVal: Object | undefined = dueRaw !== undefined ? dueRaw : dueRaw2;
  if (typeof dueVal === 'number' && isFinite(dueVal as number) && (dueVal as number) > 0) {
    due = dueVal as number;
  } else if (typeof dueVal === 'string' && (dueVal as string).trim().length > 0) {
    const s: string = (dueVal as string).trim();
    if (/^\d{4}[-/]\d{1,2}[-/]\d{1,2}$/.test(s)) {
      const p: number = parseDueDate(s);
      due = p > 0 ? p : 0;
    } else {
      const t: number = Date.parse(s);
      due = isFinite(t) && t > 0 ? t : 0;
    }
  }
  const srcRaw: Object | undefined = raw['source'];
  const source: string = typeof srcRaw === 'string' && (srcRaw as string).length > 0
    ? srcRaw as string : defaultSource;
  const createdRaw: Object | undefined = raw['created_at'];
  const updatedRaw: Object | undefined = raw['updated_at'];
  const created: number = typeof createdRaw === 'number' && (createdRaw as number) > 0
    ? createdRaw as number : now;
  const updated: number = typeof updatedRaw === 'number' && (updatedRaw as number) > 0
    ? updatedRaw as number : now;
  const linked: string[] = [];
  const lRaw: Object | undefined = raw['linked_capture_ids'];
  if (Array.isArray(lRaw)) {
    const arr: Object[] = lRaw as Object[];
    for (const x of arr) {
      if (typeof x === 'string' && (x as string).length > 0) {
        linked.push(x as string);
      }
    }
  }
  const card: TaskCard = {
    id: id, task_id: taskId, case_id: caseId, title: (title as string).trim(),
    description: desc, priority: priority, status: status, capture_type: captureType,
    due_at: due, source: source, created_at: created, updated_at: updated,
    linked_capture_ids: linked
  };
  const errs: string[] = validateTaskCard(card);
  return errs.length === 0 ? card : null;
}

export function parseTaskStore(json: string, caseId: string, now: number): TaskStoreParse {
  try {
    const root: Object = JSON.parse(json) as Object;
    if (root === null || root === undefined || typeof root !== 'object') {
      return { ok: false, tasks: [], error: '任务卡存储不是 JSON 对象' };
    }
    let arr: Object[] = [];
    if (Array.isArray(root)) {
      arr = root as Object[];
    } else {
      const ro: Record<string, Object> = root as Record<string, Object>;
      const t: Object | undefined = ro['tasks'];
      if (Array.isArray(t)) {
        arr = t as Object[];
      } else {
        return { ok: false, tasks: [], error: '任务卡存储缺少 tasks 数组' };
      }
    }
    const tasks: TaskCard[] = [];
    for (const item of arr) {
      if (item === null || item === undefined || typeof item !== 'object' || Array.isArray(item)) {
        continue;
      }
      const c: TaskCard | null = coerceTask(item as Record<string, Object>, caseId, now, 'local');
      if (c !== null) {
        tasks.push(c);
      }
    }
    return { ok: true, tasks: tasks, error: '' };
  } catch (e) {
    return { ok: false, tasks: [], error: '任务卡 JSON 解析失败' };
  }
}

/**
 * 解析桌面 GET /capture/tasks?case_id= 返回：
 * 支持 {ok:true,tasks:[...]} / {tasks:[...]} / {items:[...]} / 顶层数组；404 文本/空/非 JSON 明确失败。
 */
export function parseDesktopTasksJson(text: string, caseId: string, now: number): DesktopTasksParse {
  const trimmed: string = (text ?? '').trim();
  if (trimmed.length === 0) {
    return { ok: false, tasks: [], error: '桌面返回为空' };
  }
  try {
    const root: Object = JSON.parse(trimmed) as Object;
    if (root === null || root === undefined) {
      return { ok: false, tasks: [], error: '桌面返回为空' };
    }
    let arr: Object[] | null = null;
    if (Array.isArray(root)) {
      arr = root as Object[];
    } else if (typeof root === 'object') {
      const ro: Record<string, Object> = root as Record<string, Object>;
      if (ro['ok'] === false) {
        const msg: Object | undefined = ro['message'];
        return { ok: false, tasks: [], error: typeof msg === 'string' ? msg as string : '桌面返回 ok=false' };
      }
      const t: Object | undefined = ro['tasks'];
      const it: Object | undefined = ro['items'];
      if (Array.isArray(t)) {
        arr = t as Object[];
      } else if (Array.isArray(it)) {
        arr = it as Object[];
      } else {
        return { ok: false, tasks: [], error: '桌面返回缺少 tasks/items 数组' };
      }
    }
    if (arr === null) {
      return { ok: false, tasks: [], error: '桌面返回格式无法识别' };
    }
    const tasks: TaskCard[] = [];
    for (const item of arr) {
      if (item === null || item === undefined || typeof item !== 'object' || Array.isArray(item)) {
        continue;
      }
      const c: TaskCard | null = coerceTask(item as Record<string, Object>, caseId, now, 'desktop');
      if (c !== null) {
        tasks.push(c);
      }
    }
    return { ok: true, tasks: tasks, error: '' };
  } catch (e) {
    return { ok: false, tasks: [], error: '桌面任务返回不是有效 JSON' };
  }
}

/**
 * 合并桌面下发任务卡与本地任务卡：同一 task_id 以桌面内容更新（保留本地已关联采集记录/创建时间），
 * 本地独有任务保留；返回按状态/优先级/截止排序的列表。
 */
export function mergeTasks(local: TaskCard[], remote: TaskCard[], caseId: string): TaskCard[] {
  const out: TaskCard[] = [];
  const indexByTaskId: Map<string, number> = new Map<string, number>();
  for (const l of local) {
    const c: TaskCard = cloneCard(l);
    if (c.case_id === undefined || c.case_id.length === 0) {
      c.case_id = caseId;
    }
    indexByTaskId.set(c.task_id, out.length);
    out.push(c);
  }
  for (const r of remote) {
    const prevIdx: number | undefined = indexByTaskId.get(r.task_id);
    if (prevIdx === undefined) {
      indexByTaskId.set(r.task_id, out.length);
      out.push(cloneCard(r));
    } else {
      const prev: TaskCard = out[prevIdx];
      const merged: TaskCard = cloneCard(r);
      merged.id = prev.id.length > 0 ? prev.id : merged.id;
      merged.task_id = prev.task_id.length > 0 ? prev.task_id : merged.task_id;
      merged.case_id = caseId;
      merged.created_at = prev.created_at > 0 ? prev.created_at : merged.created_at;
      merged.linked_capture_ids = prev.linked_capture_ids.slice();
      // 本地已推进的状态保留（避免桌面旧状态回退本地进度）
      if (prev.status === 'doing' || prev.status === 'done') {
        merged.status = prev.status;
      }
      out[prevIdx] = merged;
    }
  }
  return sortTasks(out);
}
