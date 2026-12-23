// 犀照鸿蒙电脑版 · 宿主电脑感知与操控（host.* v1 契约）共享类型与工具
// 契约对齐：E:\yixiang\research_lab\host_contract.md（字段名、错误码、状态枚举与桌面端一致）

/** 统一响应信封中的权限信息 */
export interface HostPermission {
  role: string;
  mode: string;
  effective: string;
}

/** 计划步骤（host.plan / host_task_steps.steps） */
export interface TaskStep {
  idx: number;
  title: string;
  tool: string;
  op: string;
  args: Record<string, Object>;
  risk: string;
  confirm: string;
  blocked: boolean;
  verify: Record<string, Object>;
  status: string;
  attempts: number;
  started_at: string;
  finished_at: string;
  duration_ms: number;
  result: Record<string, Object>;
  evidence: Record<string, Object>;
  error: string;
}

/** 宿主任务（host_tasks 行 + 步骤） */
export interface HostTask {
  id: string;
  goal: string;
  title: string;
  status: string;
  risk: string;
  permission: string;
  actor: string;
  role: string;
  case_id: string;
  planner: string;
  steps_total: number;
  steps_done: number;
  approved: boolean;
  plan: Record<string, Object>;
  result: Record<string, Object>;
  error: string;
  created_at: string;
  started_at: string;
  finished_at: string;
  duration_ms: number;
  steps: TaskStep[];
}

/** 宿主配置（app_settings.host_config，默认值与桌面端一致） */
export interface HostConfig {
  mode: string;
  allow_shell: boolean;
  confirm_ttl_s: number;
  max_steps: number;
  step_timeout_ms: number;
  task_timeout_ms: number;
  sense_min_interval_ms: number;
  clipboard_redact: boolean;
  vision_enabled: boolean;
  watch_enabled: boolean;
  whitelist_dirs: string[];
}

export function defaultHostConfig(): HostConfig {
  return {
    mode: 'standard',
    allow_shell: true,
    confirm_ttl_s: 120,
    max_steps: 8,
    step_timeout_ms: 15000,
    task_timeout_ms: 120000,
    sense_min_interval_ms: 150,
    clipboard_redact: true,
    vision_enabled: true,
    watch_enabled: true,
    whitelist_dirs: []
  };
}

/** 创建空记录对象 */
export function rec(): Record<string, Object> {
  return {};
}

/** 安全读取字符串字段 */
export function gStr(r: Record<string, Object> | null | undefined, k: string, def: string = ''): string {
  if (!r) {
    return def;
  }
  const v: Object | undefined = r[k];
  if (v === undefined || v === null) {
    return def;
  }
  if (typeof v === 'string') {
    return v as string;
  }
  if (typeof v === 'number') {
    return (v as number).toString();
  }
  if (typeof v === 'boolean') {
    return (v as boolean) ? 'true' : 'false';
  }
  return def;
}

/** 安全读取数字字段 */
export function gNum(r: Record<string, Object> | null | undefined, k: string, def: number = 0): number {
  if (!r) {
    return def;
  }
  const v: Object | undefined = r[k];
  if (v === undefined || v === null) {
    return def;
  }
  if (typeof v === 'number') {
    return v as number;
  }
  if (typeof v === 'string') {
    const n: number = Number(v as string);
    return isNaN(n) ? def : n;
  }
  return def;
}

/** 安全读取布尔字段 */
export function gBool(r: Record<string, Object> | null | undefined, k: string, def: boolean = false): boolean {
  if (!r) {
    return def;
  }
  const v: Object | undefined = r[k];
  if (v === undefined || v === null) {
    return def;
  }
  if (typeof v === 'boolean') {
    return v as boolean;
  }
  if (typeof v === 'number') {
    return (v as number) !== 0;
  }
  if (typeof v === 'string') {
    const s: string = (v as string).toLowerCase();
    return s === 'true' || s === '1' || s === 'yes';
  }
  return def;
}

/** 安全读取对象字段 */
export function gObj(r: Record<string, Object> | null | undefined, k: string): Record<string, Object> | null {
  if (!r) {
    return null;
  }
  const v: Object | undefined = r[k];
  if (v === undefined || v === null || typeof v !== 'object') {
    return null;
  }
  if (Array.isArray(v)) {
    return null;
  }
  return v as Record<string, Object>;
}

/** 安全读取数组字段 */
export function gArr(r: Record<string, Object> | null | undefined, k: string): Object[] | null {
  if (!r) {
    return null;
  }
  const v: Object | undefined = r[k];
  if (v === undefined || v === null || !Array.isArray(v)) {
    return null;
  }
  return v as Object[];
}

/** 字符串数组（兼容数组或逗号分隔字符串） */
export function gStrList(v: Object | undefined | null): string[] {
  const out: string[] = [];
  if (v === undefined || v === null) {
    return out;
  }
  if (Array.isArray(v)) {
    const arr: Object[] = v as Object[];
    for (let i = 0; i < arr.length; i++) {
      if (typeof arr[i] === 'string') {
        const s: string = (arr[i] as string).trim();
        if (s.length > 0) {
          out.push(s);
        }
      }
    }
    return out;
  }
  if (typeof v === 'string') {
    const parts: string[] = (v as string).split(',');
    for (let i = 0; i < parts.length; i++) {
      const s: string = parts[i].trim();
      if (s.length > 0) {
        out.push(s);
      }
    }
  }
  return out;
}

/** 解析 JSON 对象（失败返回空对象） */
export function parseRec(s: string | undefined | null): Record<string, Object> {
  if (!s || s.length === 0) {
    return {};
  }
  try {
    const o: Object = JSON.parse(s) as Object;
    if (o !== null && typeof o === 'object' && !Array.isArray(o)) {
      return o as Record<string, Object>;
    }
  } catch (e) {
  }
  return {};
}

/** 补零 */
function pad2(n: number): string {
  return n < 10 ? '0' + n.toString() : n.toString();
}

/** 本地时间 "YYYY-MM-DD HH:MM:SS"（与桌面端 NowStr 一致） */
export function nowStr(d?: Date): string {
  const t: Date = d ? d : new Date();
  return t.getFullYear().toString() + '-' + pad2(t.getMonth() + 1) + '-' + pad2(t.getDate()) + ' ' +
  pad2(t.getHours()) + ':' + pad2(t.getMinutes()) + ':' + pad2(t.getSeconds());
}

/** 时间戳（毫秒） */
export function nowMs(): number {
  return new Date().getTime();
}

/** 简单哈希（djb2，用于参数摘要；不用于安全场景） */
export function simpleHash(s: string): string {
  let h: number = 5381;
  for (let i = 0; i < s.length; i++) {
    h = ((h * 33) ^ s.charCodeAt(i)) >>> 0;
  }
  return h.toString(16).padStart(8, '0');
}

/** 截断字符串（按字符数） */
export function clipStr(s: string, max: number): string {
  if (s.length <= max) {
    return s;
  }
  return s.substring(0, max) + '…';
}

/** 截断 UTF-8 字节数（近似：中文按 3 字节计） */
export function clipUtf8(s: string, maxBytes: number): string {
  let bytes: number = 0;
  let out: string = '';
  for (let i = 0; i < s.length; i++) {
    const code: number = s.charCodeAt(i);
    const b: number = code < 0x80 ? 1 : (code < 0x800 ? 2 : 3);
    if (bytes + b > maxBytes) {
      return out + '…';
    }
    bytes += b;
    out += s.charAt(i);
  }
  return out;
}

/** 生成随机 hex 串（用于任务 ID / 确认令牌；Math.random 足够用于本地标识） */
export function randHex(len: number): string {
  const chars: string = '0123456789abcdef';
  let out: string = '';
  for (let i = 0; i < len; i++) {
    out += chars.charAt(Math.floor(Math.random() * 16));
  }
  return out;
}

/** 生成唯一 ID，如 ht_xxx / hc_xxx / shot_xxx */
export function genId(prefix: string, hexLen: number = 16): string {
  const t: number = Date.now();
  return prefix + t.toString(36) + randHex(hexLen);
}

/** JSON 转字符串（失败返回 "{}"） */
export function toJson(o: Object): string {
  try {
    return JSON.stringify(o);
  } catch (e) {
    return '{}';
  }
}

/** 错误对象转中文消息 */
export function errMsg(e: Object | null | undefined): string {
  if (e === null || e === undefined) {
    return '未知错误';
  }
  const r: Record<string, Object> | null = e as Record<string, Object>;
  if (r) {
    const m: Object | undefined = r['message'];
    if (typeof m === 'string' && (m as string).length > 0) {
      const code: Object | undefined = r['code'];
      if (code !== undefined && code !== null) {
        return (m as string) + '（错误码 ' + code.toString() + '）';
      }
      return m as string;
    }
  }
  return String(e);
}

/** 错误码数字提取 */
export function errCode(e: Object | null | undefined): number {
  if (e === null || e === undefined) {
    return -1;
  }
  try {
    const r: Record<string, Object> = e as Record<string, Object>;
    const c: Object | undefined = r['code'];
    if (typeof c === 'number') {
      return c as number;
    }
    if (typeof c === 'string') {
      return Number(c as string);
    }
  } catch (err) {
  }
  return -1;
}

/** JSON null 占位对象：JSON.stringify 时经 toJSON 输出 null（ArkTS 的 Record 值类型不接受 null） */
export class JsonNullVal {
  toJSON(): Object | null {
    return null;
  }
}

export const JSON_NULL: Object = new JsonNullVal();

/** 构造 1~6 个键值对的 Record（替代未被 ArkTS 允许的无类型对象字面量） */
export function mk1(k1: string, v1: Object): Record<string, Object> {
  const r: Record<string, Object> = {};
  r[k1] = v1;
  return r;
}

export function mk2(k1: string, v1: Object, k2: string, v2: Object): Record<string, Object> {
  const r: Record<string, Object> = {};
  r[k1] = v1;
  r[k2] = v2;
  return r;
}

export function mk3(k1: string, v1: Object, k2: string, v2: Object, k3: string, v3: Object): Record<string, Object> {
  const r: Record<string, Object> = {};
  r[k1] = v1;
  r[k2] = v2;
  r[k3] = v3;
  return r;
}

export function mk4(k1: string, v1: Object, k2: string, v2: Object, k3: string, v3: Object, k4: string,
  v4: Object): Record<string, Object> {
  const r: Record<string, Object> = {};
  r[k1] = v1;
  r[k2] = v2;
  r[k3] = v3;
  r[k4] = v4;
  return r;
}

export function mk5(k1: string, v1: Object, k2: string, v2: Object, k3: string, v3: Object, k4: string,
  v4: Object, k5: string, v5: Object): Record<string, Object> {
  const r: Record<string, Object> = {};
  r[k1] = v1;
  r[k2] = v2;
  r[k3] = v3;
  r[k4] = v4;
  r[k5] = v5;
  return r;
}

/** 对象转字符串数组（用于 keycodes 等） */
export function numArrToObjArr(a: number[]): Object[] {
  const out: Object[] = [];
  for (let i = 0; i < a.length; i++) {
    out.push(a[i]);
  }
  return out;
}


/** 已知鸿蒙应用包名 ↔ 窗口标签（中文应用名）映射：受限权限下窗口列表只有 label，用于窗口识别 */
export const BUNDLE_LABELS: Record<string, string> = {
  'com.huawei.hmos.calculator': '计算器',
  'com.huawei.hmos.settings': '设置',
  'com.huawei.hmos.browser': '浏览器',
  'com.huawei.hmos.hiwrite': '笔记',
  'com.huawei.hmos.filemanager': '文件管理',
  'com.huawei.hmos.camera': '相机',
  'com.huawei.hmos.photos': '图库',
  'com.huawei.hmos.clock': '时钟',
  'com.huawei.hmos.calendar': '日历',
  'com.huawei.hmsapp.music': '音乐',
  'com.huawei.hmos.videoplayer': '视频',
  'com.huawei.hmos.soundrecorder': '录音机',
  'com.huawei.hmsapp.appgallery': '应用市场',
  'com.huawei.hmos.taskmanager': '任务管理器',
  'com.huawei.hmos.screenshot': '截图',
  'com.tencent.wechat.pc': '微信',
  'com.tencent.harmonyqq': 'QQ',
  'cn.wps.office.hap': 'WPS Office',
  'com.xizhao.pc': '犀照'
};

export function labelByBundle(bundle: string): string {
  const v: string | undefined = BUNDLE_LABELS[bundle];
  return v !== undefined ? v : '';
}

export function bundleByLabel(label: string): string {
  const k: string = (label || '').trim();
  if (k.length === 0) {
    return '';
  }
  const keys: string[] = Object.keys(BUNDLE_LABELS);
  for (let i = 0; i < keys.length; i++) {
    const v: string = BUNDLE_LABELS[keys[i]];
    if (v === k || k.indexOf(v) >= 0 || v.indexOf(k) >= 0) {
      return keys[i];
    }
  }
  return '';
}
