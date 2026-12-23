// 多设备协同扫描会话客户端：
//  - 封装 /scan/session/join、/scan/session/heartbeat、/scan/fragment_begin、
//    /scan/chunk、/scan/fragment_finish、/scan/session/status 真实 HTTP 调用；
//  - 所有请求携带 X-Sync-Token（复用 SyncAuth），会话内请求额外携带 X-Device-Token；
//  - 分块读取本地文件（fs.openSync/readSync，按服务端 chunk_size 对齐），
//    支持按 begin 返回的 received 列表续传跳过已收块；
//  - SHA256 使用 @kit.CryptoArchitectureKit 真实计算（分段 update + digest）；
//  - 5 秒心跳定时器（会话中）；
//  - 活动会话持久化到 filesDir/scan_sessions.json（含 device_token 与已上传标记）。
import { http } from '@kit.NetworkKit';
import { fileIo } from '@kit.CoreFileKit';
import { cryptoFramework } from '@kit.CryptoArchitectureKit';
import { util } from '@kit.ArkTS';
import { agentRepo } from '../agent/AgentRepository';
import { syncAuthHeaders } from '../agent/SyncAuth';
import { FileUtil } from '../common/FileUtil';
import { EncryptUtil } from '../data/EncryptUtil';
import { deriveScanBaseUrlPure } from '../common/NetUrl';

const DEFAULT_CHUNK_SIZE: number = 512 * 1024;
const MAX_CHUNK_SIZE: number = 2 * 1024 * 1024;
export const SCAN_HEARTBEAT_INTERVAL_MS: number = 5000;
const SESSION_STORE_FILE: string = 'scan_sessions.json';

// ===== 错误类型与工具 =====

export class ScanSessionError extends Error {
  code: string;
  httpStatus: number;

  constructor(httpStatus: number, code: string, message: string) {
    super(message);
    this.name = 'ScanSessionError';
    this.httpStatus = httpStatus;
    this.code = code;
  }
}

export function scanErrorText(e: Object): string {
  if (e instanceof ScanSessionError) {
    return (e as ScanSessionError).message;
  }
  if (e instanceof Error) {
    const m: string = (e as Error).message;
    return m.length > 0 ? m : (e as Error).name;
  }
  try {
    return JSON.stringify(e);
  } catch (err) {
    return 'unknown error';
  }
}

function optString(v: Object | undefined): string {
  if (typeof v === 'string') {
    return v as string;
  }
  if (typeof v === 'number') {
    return `${v as number}`;
  }
  return '';
}

function optNumber(v: Object | undefined, fallback: number): number {
  if (typeof v === 'number') {
    const n: number = v as number;
    if (!isNaN(n) && isFinite(n)) {
      return n;
    }
  }
  if (typeof v === 'string') {
    const n: number = Number((v as string).trim());
    if (!isNaN(n) && isFinite(n)) {
      return n;
    }
  }
  return fallback;
}

function optBool(v: Object | undefined, fallback: boolean): boolean {
  if (typeof v === 'boolean') {
    return v as boolean;
  }
  return fallback;
}

function bytesToHex(bytes: Uint8Array): string {
  const HEX: string = '0123456789abcdef';
  let out: string = '';
  for (let i: number = 0; i < bytes.length; i++) {
    const b: number = bytes[i] & 0xff;
    out += HEX.charAt((b >> 4) & 0x0f) + HEX.charAt(b & 0x0f);
  }
  return out;
}

/** 由 agentBase（8766）推导协同扫描服务地址：保留协议、路径前缀与 IPv6 方括号，只替换/补端口 8767 */
export function deriveScanBaseUrl(agentBase: string): string {
  return deriveScanBaseUrlPure(agentBase, 8767);
}

function mergeStatusText(v: Object | undefined): string {
  if (typeof v === 'string') {
    return v as string;
  }
  if (typeof v === 'number') {
    return `${v as number}`;
  }
  if (typeof v === 'object' && v !== null && !Array.isArray(v)) {
    const o: Record<string, Object> = v as Record<string, Object>;
    const keys: string[] = ['status', 'state', 'phase', 'stage'];
    for (const k of keys) {
      const x: Object | undefined = o[k];
      if (typeof x === 'string' && (x as string).length > 0) {
        return x as string;
      }
    }
  }
  return '';
}

function parseParticipantCount(v: Object | undefined): number {
  if (typeof v === 'number') {
    return v as number;
  }
  if (Array.isArray(v)) {
    return (v as Object[]).length;
  }
  if (typeof v === 'object' && v !== null) {
    const o: Record<string, Object> = v as Record<string, Object>;
    if (typeof o['count'] === 'number') {
      return o['count'] as number;
    }
    if (Array.isArray(o['participants'])) {
      return (o['participants'] as Object[]).length;
    }
  }
  return 0;
}

function parseParticipantsList(v: Object | undefined): Object[] {
  if (Array.isArray(v)) {
    return v as Object[];
  }
  if (typeof v === 'object' && v !== null) {
    const o: Record<string, Object> = v as Record<string, Object>;
    if (Array.isArray(o['participants'])) {
      return o['participants'] as Object[];
    }
  }
  return [];
}

function parseNotices(v: Object | undefined): string[] {
  const out: string[] = [];
  if (Array.isArray(v)) {
    const arr: Object[] = v as Object[];
    for (const it of arr) {
      if (typeof it === 'string') {
        const s: string = it as string;
        if (s.length > 0) {
          out.push(s);
        }
      } else if (typeof it === 'object' && it !== null) {
        const o: Record<string, Object> = it as Record<string, Object>;
        const t: string = optString(o['text'] ?? o['message'] ?? o['msg']);
        if (t.length > 0) {
          out.push(t);
        }
      }
    }
  } else if (typeof v === 'string') {
    const s: string = v as string;
    if (s.length > 0) {
      out.push(s);
    }
  }
  return out;
}

function parseFragmentSummary(v: Object): ScanFragmentSummary {
  const o: Record<string, Object> = v as Record<string, Object>;
  return {
    fragment_id: optString(o['fragment_id'] ?? o['id']),
    name: optString(o['name']),
    status: optString(o['status'] ?? o['state']),
    bytes: optNumber(o['bytes'] ?? o['size'], 0),
    sha256: optString(o['sha256']),
    device_id: optString(o['device_id']),
    device_name: optString(o['device_name']),
    slice_label: optString(o['slice_label'])
  };
}

// ===== 数据结构 =====

export interface ScanUploadConfig {
  chunk_size: number;
  max_fragment_mb: number;
}

export interface ScanJoinResult {
  session_id: string;
  device_id: string;
  device_token: string;
  slice_label: string;
  session_rev: number;
  upload: ScanUploadConfig;
}

export interface ScanHeartbeatResult {
  participants: number;
  merge_status: string;
  notices: string[];
}

export interface ScanFragmentBeginResult {
  upload_id: string;
  fragment_id: string;
  received: number[];
}

export interface ScanChunkResult {
  received_count: number;
  total_chunks: number;
}

export interface ScanFragmentFinishResult {
  status: string;
}

export interface ScanFragmentSummary {
  fragment_id: string;
  name: string;
  status: string;
  bytes: number;
  sha256: string;
  device_id: string;
  device_name: string;
  slice_label: string;
}

export interface ScanSessionStatus {
  session: Record<string, Object>;
  participants: Object[];
  participantsCount: number;
  fragments: ScanFragmentSummary[];
  merge_status: string;
  result: Record<string, Object> | null;
  raw: Record<string, Object>;
}

export interface ScanUploadProgress {
  stage: string;
  uploaded: number;
  total: number;
  percent: number;
  resumed: number;
}

export interface ScanUploadOptions {
  sessionId: string;
  deviceToken: string;
  fragmentId: string;
  name: string;
  localPath: string;
  bytes: number;
  sha256: string;
  chunkSize: number;
  meta: Record<string, Object>;
  onProgress?: (p: ScanUploadProgress) => void;
}

export interface ScanUploadOutcome {
  fragment_id: string;
  upload_id: string;
  bytes: number;
  sha256: string;
  chunks: number;
  uploaded_chunks: number;
  resumed_chunks: number;
  status: string;
}

export interface ScanHeartbeatProgress {
  frames: number;
  phase: string;
  qc: Record<string, Object>;
}

// ===== 会话持久化（filesDir/scan_sessions.json） =====

export interface ScanSessionRecord {
  session_id: string;
  device_id: string;
  device_token: string;
  slice_label: string;
  join_code: string;
  device_name: string;
  session_rev: number;
  chunk_size: number;
  max_fragment_mb: number;
  joined_at: number;
  participants: number;
  merge_status: string;
  notices: string[];
  uploaded_fragment_ids: string[];
  /** 源文件标识 -> stable fragment_id 映射 */
  fragment_ids: Record<string, string>;
}

interface ScanSessionsFile {
  active_session_id: string;
  sessions: ScanSessionRecord[];
}

export class ScanSessionStore {
  private filePath(): string {
    return FileUtil.filesPath(SESSION_STORE_FILE);
  }

  private normalizeRecord(item: Object): ScanSessionRecord | null {
    if (typeof item !== 'object' || item === null || Array.isArray(item)) {
      return null;
    }
    const o: Record<string, Object> = item as Record<string, Object>;
    const sid: string = optString(o['session_id']);
    if (sid.length === 0) {
      return null;
    }
    const notices: string[] = [];
    if (Array.isArray(o['notices'])) {
      for (const n of o['notices'] as Object[]) {
        if (typeof n === 'string') {
          notices.push(n as string);
        }
      }
    }
    const uploaded: string[] = [];
    if (Array.isArray(o['uploaded_fragment_ids'])) {
      for (const u of o['uploaded_fragment_ids'] as Object[]) {
        if (typeof u === 'string') {
          uploaded.push(u as string);
        }
      }
    }
    const fragMap: Record<string, string> = {};
    const rawMap: Object | undefined = o['fragment_ids'];
    if (typeof rawMap === 'object' && rawMap !== null && !Array.isArray(rawMap)) {
      const m: Record<string, Object> = rawMap as Record<string, Object>;
      const keys: string[] = Object.keys(m);
      for (const k of keys) {
        const v: Object = m[k];
        if (typeof v === 'string') {
          fragMap[k] = v as string;
        }
      }
    }
    return {
      session_id: sid,
      device_id: optString(o['device_id']),
      device_token: this.decodeToken(optString(o['device_token'])),
      slice_label: optString(o['slice_label']),
      join_code: optString(o['join_code']),
      device_name: optString(o['device_name']),
      session_rev: optNumber(o['session_rev'], 0),
      chunk_size: optNumber(o['chunk_size'], DEFAULT_CHUNK_SIZE),
      max_fragment_mb: optNumber(o['max_fragment_mb'], 0),
      joined_at: optNumber(o['joined_at'], 0),
      participants: optNumber(o['participants'], 0),
      merge_status: optString(o['merge_status']),
      notices: notices,
      uploaded_fragment_ids: uploaded,
      fragment_ids: fragMap
    };
  }

  private legacyTokenMigration: boolean = false;

  private decodeToken(raw: string): string {
    if (raw.length === 0) {
      return '';
    }
    if (EncryptUtil.isEncrypted(raw)) {
      try {
        return EncryptUtil.decryptSync(raw);
      } catch (e) {
        console.error('[ScanSessionStore] decrypt device_token failed, keep ciphertext untouched');
        return '';
      }
    }
    // 旧明文令牌：标记迁移，加载完成后加密重写
    this.legacyTokenMigration = true;
    return raw;
  }

  load(): ScanSessionsFile {
    const empty: ScanSessionsFile = { active_session_id: '', sessions: [] };
    try {
      if (!FileUtil.isReady()) {
        return empty;
      }
      const p: string = this.filePath();
      if (!FileUtil.exists(p)) {
        return empty;
      }
      const text: string = FileUtil.readText(p);
      if (text.trim().length === 0) {
        return empty;
      }
      const raw: Object = JSON.parse(text) as Object;
      if (typeof raw !== 'object' || raw === null || Array.isArray(raw)) {
        return empty;
      }
      const o: Record<string, Object> = raw as Record<string, Object>;
      const out: ScanSessionsFile = { active_session_id: optString(o['active_session_id']), sessions: [] };
      this.legacyTokenMigration = false;
      const arr: Object | undefined = o['sessions'];
      if (Array.isArray(arr)) {
        for (const it of arr as Object[]) {
          const rec: ScanSessionRecord | null = this.normalizeRecord(it);
          if (rec !== null) {
            out.sessions.push(rec);
          }
        }
      }
      if (this.legacyTokenMigration) {
        this.save(out);
      }
      return out;
    } catch (e) {
      return empty;
    }
  }

  /** 序列化时加密 device_token，避免明文落盘 */
  private serialize(file: ScanSessionsFile): string {
    const outSessions: Object[] = [];
    for (const r of file.sessions) {
      let token: string = r.device_token;
      if (token.length > 0 && !EncryptUtil.isEncrypted(token)) {
        token = EncryptUtil.encryptSync(token);
      }
      const item: Record<string, Object> = {
        'session_id': r.session_id,
        'device_id': r.device_id,
        'device_token': token,
        'slice_label': r.slice_label,
        'join_code': r.join_code,
        'device_name': r.device_name,
        'session_rev': r.session_rev,
        'chunk_size': r.chunk_size,
        'max_fragment_mb': r.max_fragment_mb,
        'joined_at': r.joined_at,
        'participants': r.participants,
        'merge_status': r.merge_status,
        'notices': r.notices,
        'uploaded_fragment_ids': r.uploaded_fragment_ids,
        'fragment_ids': r.fragment_ids
      };
      outSessions.push(item);
    }
    const root: Record<string, Object> = {
      'active_session_id': file.active_session_id,
      'sessions': outSessions
    };
    return JSON.stringify(root);
  }

  save(file: ScanSessionsFile): void {
    try {
      if (!FileUtil.isReady()) {
        return;
      }
      // 加密不可用时不写盘（避免明文落盘），内存态继续可用
      if (!EncryptUtil.isReady()) {
        for (const r of file.sessions) {
          if (r.device_token.length > 0) {
            console.error('[ScanSessionStore] crypto not ready, skip persist to avoid plaintext token');
            return;
          }
        }
      }
      const p: string = this.filePath();
      const ok: boolean = FileUtil.atomicWriteText(p, this.serialize(file));
      if (!ok) {
        console.error('[ScanSessionStore] atomic save failed');
      }
    } catch (e) {
      // 持久化失败不影响在线流程（仅内存继续）
      console.error(`[ScanSessionStore] save failed: ${scanErrorText(e as Object)}`);
    }
  }

  /** 清除本机会话记录（会话失效后重新加入前使用） */
  removeSession(sessionId: string): void {
    const file: ScanSessionsFile = this.load();
    const kept: ScanSessionRecord[] = file.sessions.filter((r: ScanSessionRecord): boolean => r.session_id !== sessionId);
    if (kept.length === file.sessions.length) {
      return;
    }
    file.sessions = kept;
    if (file.active_session_id === sessionId) {
      file.active_session_id = kept.length > 0 ? kept[0].session_id : '';
    }
    this.save(file);
  }

  /** 清空全部本机会话文件（安全销毁） */
  purgeAll(): void {
    try {
      if (!FileUtil.isReady()) {
        return;
      }
      const p: string = this.filePath();
      if (FileUtil.exists(p)) {
        fileIo.unlinkSync(p);
      }
    } catch (e) { /* ignore */ }
  }

  getActive(): ScanSessionRecord | null {
    const file: ScanSessionsFile = this.load();
    if (file.active_session_id.length === 0) {
      return null;
    }
    return this.findIn(file.sessions, file.active_session_id);
  }

  getById(sessionId: string): ScanSessionRecord | null {
    if (sessionId.length === 0) {
      return null;
    }
    const file: ScanSessionsFile = this.load();
    return this.findIn(file.sessions, sessionId);
  }

  private findIn(list: ScanSessionRecord[], sessionId: string): ScanSessionRecord | null {
    for (const r of list) {
      if (r.session_id === sessionId) {
        return r;
      }
    }
    return null;
  }

  /** 加入会话后 upsert 并设为活动会话 */
  upsert(rec: ScanSessionRecord): void {
    const file: ScanSessionsFile = this.load();
    const next: ScanSessionRecord[] = [];
    let replaced: boolean = false;
    for (const r of file.sessions) {
      if (r.session_id === rec.session_id) {
        next.push(rec);
        replaced = true;
      } else {
        next.push(r);
      }
    }
    if (!replaced) {
      next.push(rec);
    }
    file.sessions = next;
    file.active_session_id = rec.session_id;
    this.save(file);
  }

  setActive(sessionId: string): void {
    const file: ScanSessionsFile = this.load();
    file.active_session_id = sessionId;
    this.save(file);
  }

  updateHeartbeat(sessionId: string, participants: number, mergeStatus: string, notices: string[]): void {
    const file: ScanSessionsFile = this.load();
    const rec: ScanSessionRecord | null = this.findIn(file.sessions, sessionId);
    if (rec === null) {
      return;
    }
    rec.participants = participants;
    rec.merge_status = mergeStatus;
    rec.notices = notices.slice();
    this.save(file);
  }

  markUploaded(sessionId: string, fragmentId: string): void {
    if (fragmentId.length === 0) {
      return;
    }
    const file: ScanSessionsFile = this.load();
    const rec: ScanSessionRecord | null = this.findIn(file.sessions, sessionId);
    if (rec === null) {
      return;
    }
    if (rec.uploaded_fragment_ids.indexOf(fragmentId) < 0) {
      rec.uploaded_fragment_ids.push(fragmentId);
      this.save(file);
    }
  }

  isUploaded(sessionId: string, fragmentId: string): boolean {
    const rec: ScanSessionRecord | null = this.getById(sessionId);
    if (rec === null) {
      return false;
    }
    return rec.uploaded_fragment_ids.indexOf(fragmentId) >= 0;
  }

  /** 为同一源文件返回稳定的 fragment_id（首次生成并持久化） */
  ensureFragmentId(sessionId: string, sourceKey: string, generated: string): string {
    const file: ScanSessionsFile = this.load();
    const rec: ScanSessionRecord | null = this.findIn(file.sessions, sessionId);
    if (rec === null) {
      return generated;
    }
    const existing: string | undefined = rec.fragment_ids[sourceKey];
    if (existing !== undefined && existing.length > 0) {
      return existing;
    }
    rec.fragment_ids[sourceKey] = generated;
    this.save(file);
    return generated;
  }

  getFragmentId(sessionId: string, sourceKey: string): string {
    const rec: ScanSessionRecord | null = this.getById(sessionId);
    if (rec === null) {
      return '';
    }
    const existing: string | undefined = rec.fragment_ids[sourceKey];
    return existing !== undefined ? existing : '';
  }
}

export const scanSessionStore: ScanSessionStore = new ScanSessionStore();

// ===== HTTP 客户端 =====

export class ScanSessionClient {
  private baseUrl(): string {
    const cfg = agentRepo.getConfig();
    const derived: string = deriveScanBaseUrl(cfg.baseUrl);
    if (derived.length > 0) {
      return derived;
    }
    return deriveScanBaseUrl('http://127.0.0.1');
  }

  private errorFrom(status: number, obj: Record<string, Object> | null, rawText: string, isLogical: boolean): ScanSessionError {
    let msg: string = '';
    let code: string = '';
    if (obj !== null) {
      msg = optString(obj['message'] ?? obj['error'] ?? obj['msg'] ?? obj['detail']);
      code = optString(obj['code'] ?? obj['error_code'] ?? obj['err_code']);
    }
    if (msg.length === 0 && rawText.trim().length > 0) {
      msg = rawText.trim().substring(0, 160);
    }
    if (msg.length === 0) {
      msg = isLogical ? '服务端拒绝请求' : `HTTP ${status}`;
    }
    const codePart: string = code.length > 0 ? `（${code}）` : '';
    if (isLogical) {
      return new ScanSessionError(status, code.length > 0 ? code : 'REJECTED', `服务端拒绝${codePart}：${msg}`);
    }
    return new ScanSessionError(status, code.length > 0 ? code : `HTTP_${status}`, `HTTP ${status}${codePart}：${msg}`);
  }

  private parseResponse(res: http.HttpResponse): Record<string, Object> {
    const status: number = res.responseCode;
    const text: string = typeof res.result === 'string' ? res.result as string : '';
    let obj: Record<string, Object> | null = null;
    if (text.trim().length > 0) {
      try {
        const parsed: Object = JSON.parse(text) as Object;
        if (typeof parsed === 'object' && parsed !== null && !Array.isArray(parsed)) {
          obj = parsed as Record<string, Object>;
        }
      } catch (e) {
        obj = null;
      }
    }
    if (status < 200 || status >= 300) {
      throw this.errorFrom(status, obj, text, false);
    }
    if (obj === null) {
      throw new ScanSessionError(status, 'BAD_RESPONSE',
        `HTTP ${status}：服务端返回非 JSON 响应${text.trim().length > 0 ? '：' + text.trim().substring(0, 120) : ''}`);
    }
    if (obj['ok'] === false) {
      throw this.errorFrom(status, obj, text, true);
    }
    return obj;
  }

  private async requestJson(method: http.RequestMethod, path: string,
    body: Record<string, Object> | null, deviceToken: string, readTimeout: number): Promise<Record<string, Object>> {
    const cfg = agentRepo.getConfig();
    const base: string = this.baseUrl();
    const header: Record<string, string> = syncAuthHeaders(cfg, body !== null);
    const token: string = deviceToken.trim();
    if (token.length > 0) {
      header['X-Device-Token'] = token;
    }
    const options: http.HttpRequestOptions = {
      method: method,
      header: header,
      expectDataType: http.HttpDataType.STRING,
      connectTimeout: 8000,
      readTimeout: readTimeout
    };
    if (body !== null) {
      options.extraData = JSON.stringify(body);
    }
    const req: http.HttpRequest = http.createHttp();
    try {
      const res: http.HttpResponse = await req.request(`${base}${path}`, options);
      return this.parseResponse(res);
    } catch (e) {
      if (e instanceof ScanSessionError) {
        throw e;
      }
      throw new ScanSessionError(0, 'NETWORK', `网络异常（${base}${path}）：${scanErrorText(e as Object)}`);
    } finally {
      req.destroy();
    }
  }

  private async requestBinary(path: string, data: ArrayBuffer, deviceToken: string, readTimeout: number): Promise<Record<string, Object>> {
    const cfg = agentRepo.getConfig();
    const base: string = this.baseUrl();
    const header: Record<string, string> = syncAuthHeaders(cfg, false);
    header['Content-Type'] = 'application/octet-stream';
    const token: string = deviceToken.trim();
    if (token.length > 0) {
      header['X-Device-Token'] = token;
    }
    const req: http.HttpRequest = http.createHttp();
    try {
      const res: http.HttpResponse = await req.request(`${base}${path}`, {
        method: http.RequestMethod.POST,
        header: header,
        extraData: data,
        expectDataType: http.HttpDataType.STRING,
        connectTimeout: 15000,
        readTimeout: readTimeout
      });
      return this.parseResponse(res);
    } catch (e) {
      if (e instanceof ScanSessionError) {
        throw e;
      }
      throw new ScanSessionError(0, 'NETWORK', `网络异常（${base}${path}）：${scanErrorText(e as Object)}`);
    } finally {
      req.destroy();
    }
  }

  // ===== 会话接口 =====

  async join(joinCode: string, deviceName: string, caps?: Record<string, Object>): Promise<ScanJoinResult> {
    const capsBody: Record<string, Object> = caps !== undefined ? caps : this.defaultCaps();
    const body: Record<string, Object> = {
      'join_code': joinCode.trim(),
      'device_name': deviceName.trim(),
      'caps': capsBody
    };
    const obj: Record<string, Object> = await this.requestJson(
      http.RequestMethod.POST, '/scan/session/join', body, '', 12000);
    const sessionId: string = optString(obj['session_id']);
    const deviceId: string = optString(obj['device_id']);
    const deviceToken: string = optString(obj['device_token']);
    if (sessionId.length === 0 || deviceToken.length === 0) {
      throw new ScanSessionError(200, 'BAD_JOIN_RESPONSE', '加入响应缺少 session_id 或 device_token');
    }
    let chunkSize: number = DEFAULT_CHUNK_SIZE;
    let maxMb: number = 0;
    const up: Object | undefined = obj['upload'];
    if (typeof up === 'object' && up !== null && !Array.isArray(up)) {
      const u: Record<string, Object> = up as Record<string, Object>;
      chunkSize = optNumber(u['chunk_size'], DEFAULT_CHUNK_SIZE);
      maxMb = optNumber(u['max_fragment_mb'], 0);
    }
    if (chunkSize <= 0) {
      chunkSize = DEFAULT_CHUNK_SIZE;
    }
    if (chunkSize > MAX_CHUNK_SIZE) {
      chunkSize = MAX_CHUNK_SIZE;
    }
    return {
      session_id: sessionId,
      device_id: deviceId,
      device_token: deviceToken,
      slice_label: optString(obj['slice_label']),
      session_rev: optNumber(obj['session_rev'], 0),
      upload: { chunk_size: chunkSize, max_fragment_mb: maxMb }
    };
  }

  private defaultCaps(): Record<string, Object> {
    return {
      'platform': 'harmonyos',
      'recon': ['3dgs'],
      'device_type': 'phone',
      'caps_version': 1
    };
  }

  async heartbeat(sessionId: string, deviceToken: string, frames: number, phase: string,
    qc: Record<string, Object>): Promise<ScanHeartbeatResult> {
    const progress: Record<string, Object> = { 'frames': frames, 'phase': phase };
    const body: Record<string, Object> = {
      'session_id': sessionId,
      'progress': progress,
      'qc': qc
    };
    const obj: Record<string, Object> = await this.requestJson(
      http.RequestMethod.POST, '/scan/session/heartbeat', body, deviceToken, 10000);
    return {
      participants: parseParticipantCount(obj['participants']),
      merge_status: mergeStatusText(obj['merge_status']),
      notices: parseNotices(obj['notices'])
    };
  }

  async fragmentBegin(sessionId: string, deviceToken: string, name: string, bytes: number,
    sha256: string, chunkSize: number, fragmentId: string, meta: Record<string, Object>): Promise<ScanFragmentBeginResult> {
    const body: Record<string, Object> = {
      'session_id': sessionId,
      'name': name,
      'bytes': bytes,
      'sha256': sha256,
      'meta': meta
    };
    if (fragmentId.trim().length > 0) {
      body['fragment_id'] = fragmentId.trim();
    }
    if (chunkSize > 0) {
      body['chunk_size'] = chunkSize;
    }
    const obj: Record<string, Object> = await this.requestJson(
      http.RequestMethod.POST, '/scan/fragment_begin', body, deviceToken, 20000);
    const uploadId: string = optString(obj['upload_id']);
    const fragId: string = optString(obj['fragment_id']);
    if (uploadId.length === 0) {
      throw new ScanSessionError(200, 'BAD_BEGIN_RESPONSE', 'fragment_begin 响应缺少 upload_id');
    }
    const received: number[] = [];
    const rawRecv: Object | undefined = obj['received'];
    if (Array.isArray(rawRecv)) {
      for (const it of rawRecv as Object[]) {
        const idx: number = optNumber(it, -1);
        if (idx >= 0) {
          received.push(Math.floor(idx));
        }
      }
    }
    return {
      upload_id: uploadId,
      fragment_id: fragId.length > 0 ? fragId : fragmentId,
      received: received
    };
  }

  async uploadChunk(uploadId: string, index: number, deviceToken: string, data: ArrayBuffer): Promise<ScanChunkResult> {
    const path: string = `/scan/chunk?upload_id=${encodeURIComponent(uploadId)}&index=${index}`;
    const obj: Record<string, Object> = await this.requestBinary(path, data, deviceToken, 60000);
    return {
      received_count: optNumber(obj['received_count'], 0),
      total_chunks: optNumber(obj['total_chunks'], 0)
    };
  }

  async fragmentFinish(uploadId: string, deviceToken: string): Promise<ScanFragmentFinishResult> {
    const body: Record<string, Object> = { 'upload_id': uploadId };
    const obj: Record<string, Object> = await this.requestJson(
      http.RequestMethod.POST, '/scan/fragment_finish', body, deviceToken, 60000);
    return { status: optString(obj['status']) };
  }

  async status(sessionId: string, deviceToken: string): Promise<ScanSessionStatus> {
    const path: string = `/scan/session/status?session_id=${encodeURIComponent(sessionId)}`;
    const obj: Record<string, Object> = await this.requestJson(
      http.RequestMethod.GET, path, null, deviceToken, 15000);
    let session: Record<string, Object> = {};
    const rawSession: Object | undefined = obj['session'];
    if (typeof rawSession === 'object' && rawSession !== null && !Array.isArray(rawSession)) {
      session = rawSession as Record<string, Object>;
    }
    const fragments: ScanFragmentSummary[] = [];
    const rawFrags: Object | undefined = obj['fragments'];
    if (Array.isArray(rawFrags)) {
      for (const it of rawFrags as Object[]) {
        if (typeof it === 'object' && it !== null && !Array.isArray(it)) {
          fragments.push(parseFragmentSummary(it));
        }
      }
    } else if (typeof rawFrags === 'object' && rawFrags !== null) {
      const map: Record<string, Object> = rawFrags as Record<string, Object>;
      const keys: string[] = Object.keys(map);
      for (const k of keys) {
        const it: Object = map[k];
        if (typeof it === 'object' && it !== null && !Array.isArray(it)) {
          const f: ScanFragmentSummary = parseFragmentSummary(it);
          if (f.fragment_id.length === 0) {
            f.fragment_id = k;
          }
          fragments.push(f);
        }
      }
    }
    // 合并状态/结果：优先顶层字段（服务端本轮），否则兼容读取 session.status/session.result
    let mergeStatus: string = mergeStatusText(obj['merge_status']);
    if (mergeStatus.length === 0) {
      mergeStatus = mergeStatusText(session['merge_status']);
      if (mergeStatus.length === 0) {
        mergeStatus = mergeStatusText(session['status']);
      }
    }
    let result: Record<string, Object> | null = null;
    const rawResult: Object | undefined = obj['result'];
    if (typeof rawResult === 'object' && rawResult !== null && !Array.isArray(rawResult)) {
      result = rawResult as Record<string, Object>;
    } else if (typeof rawResult === 'string' && (rawResult as string).trim().length > 0) {
      try {
        const parsed: Object = JSON.parse(rawResult as string) as Object;
        if (typeof parsed === 'object' && parsed !== null && !Array.isArray(parsed)) {
          result = parsed as Record<string, Object>;
        }
      } catch (e) { /* 非 JSON 字符串忽略 */ }
    }
    if (result === null) {
      const rawSessionResult: Object | undefined = session['result'];
      if (typeof rawSessionResult === 'object' && rawSessionResult !== null && !Array.isArray(rawSessionResult)) {
        result = rawSessionResult as Record<string, Object>;
      } else if (typeof rawSessionResult === 'string' && (rawSessionResult as string).trim().length > 0) {
        try {
          const parsed2: Object = JSON.parse(rawSessionResult as string) as Object;
          if (typeof parsed2 === 'object' && parsed2 !== null && !Array.isArray(parsed2)) {
            result = parsed2 as Record<string, Object>;
          }
        } catch (e) { /* ignore */ }
      }
    }
    const participants: Object[] = parseParticipantsList(obj['participants']);
    return {
      session: session,
      participants: participants,
      participantsCount: parseParticipantCount(obj['participants']),
      fragments: fragments,
      merge_status: mergeStatus,
      result: result,
      raw: obj
    };
  }

  // ===== 真实 SHA256 =====

  async sha256Text(text: string): Promise<string> {
    const enc: util.TextEncoder = new util.TextEncoder();
    const bytes: Uint8Array = enc.encodeInto(text);
    const md: cryptoFramework.Md = cryptoFramework.createMd('SHA256');
    await md.update({ data: bytes });
    const out: cryptoFramework.DataBlob = await md.digest();
    return bytesToHex(out.data);
  }

  /** 分段读取文件并真实计算 SHA256（不整文件读入内存） */
  async sha256File(path: string): Promise<string> {
    const md: cryptoFramework.Md = cryptoFramework.createMd('SHA256');
    const f = fileIo.openSync(path, fileIo.OpenMode.READ_ONLY);
    try {
      const size: number = fileIo.statSync(f.fd).size;
      let remain: number = size;
      const READ_CHUNK: number = 512 * 1024;
      while (remain > 0) {
        const want: number = Math.min(READ_CHUNK, remain);
        const ab: ArrayBuffer = new ArrayBuffer(want);
        let got: number = 0;
        while (got < want) {
          const part: ArrayBuffer = new ArrayBuffer(want - got);
          const n: number = fileIo.readSync(f.fd, part, { length: want - got });
          if (n <= 0) {
            break;
          }
          new Uint8Array(ab).set(new Uint8Array(part, 0, n), got);
          got += n;
        }
        if (got <= 0) {
          break;
        }
        const view: Uint8Array = got === want ? new Uint8Array(ab) : new Uint8Array(ab).subarray(0, got);
        await md.update({ data: view });
        remain -= got;
      }
    } finally {
      fileIo.closeSync(f);
    }
    const out: cryptoFramework.DataBlob = await md.digest();
    return bytesToHex(out.data);
  }

  // ===== 分块上传（begin → 跳过已收块 → 逐块 /scan/chunk → finish） =====

  /** fragment_begin 返回 409（片段已存在）时查询状态：终态视为成功，否则抛永久错误 */
  private async resolveExistingFragment(opts: ScanUploadOptions,
    original: ScanSessionError): Promise<ScanUploadOutcome> {
    const st: ScanSessionStatus = await this.status(opts.sessionId, opts.deviceToken);
    const targetId: string = opts.fragmentId.trim();
    for (const f of st.fragments) {
      if (targetId.length > 0 && f.fragment_id === targetId) {
        const s: string = f.status.toLowerCase();
        if (s === 'verified' || s === 'merged' || s === 'aligned' || s === 'conflict') {
          return {
            fragment_id: f.fragment_id.length > 0 ? f.fragment_id : targetId,
            upload_id: f.fragment_id.length > 0 ? f.fragment_id : targetId,
            bytes: opts.bytes,
            sha256: opts.sha256,
            chunks: opts.chunkSize > 0 ? Math.max(1, Math.ceil(opts.bytes / opts.chunkSize)) : 1,
            uploaded_chunks: 0,
            resumed_chunks: 0,
            status: s
          };
        }
        throw new ScanSessionError(409, 'E_FRAGMENT_CONFLICT',
          `片段已存在但状态为 ${f.status.length > 0 ? f.status : '未知'}，请人工处理`);
      }
    }
    throw original;
  }

  async uploadFragment(opts: ScanUploadOptions): Promise<ScanUploadOutcome> {
    let begin: ScanFragmentBeginResult;
    try {
      begin = await this.fragmentBegin(
        opts.sessionId, opts.deviceToken, opts.name, opts.bytes, opts.sha256,
        opts.chunkSize, opts.fragmentId, opts.meta);
    } catch (e) {
      if (e instanceof ScanSessionError) {
        const se: ScanSessionError = e as ScanSessionError;
        const code: string = se.code.toUpperCase();
        if (se.httpStatus === 409 && (code === 'E_FRAGMENT_CONFLICT' || code === 'E_FRAGMENT_STATE' ||
          se.message.indexOf('fragment_id 已存在') >= 0)) {
          return await this.resolveExistingFragment(opts, se);
        }
        throw se;
      }
      throw new ScanSessionError(0, 'NETWORK', scanErrorText(e as Object));
    }
    const uploadId: string = begin.upload_id;
    const fragId: string = begin.fragment_id.length > 0 ? begin.fragment_id : opts.fragmentId;
    const chunkSize: number = opts.chunkSize > 0 ? opts.chunkSize : DEFAULT_CHUNK_SIZE;
    const totalChunks: number = Math.max(1, Math.ceil(opts.bytes / chunkSize));
    const received: Set<number> = new Set<number>();
    for (const i of begin.received) {
      if (i >= 0 && i < totalChunks) {
        received.add(i);
      }
    }
    let uploaded: number = 0;
    const resumed: number = received.size;
    const report = (stage: string): void => {
      if (opts.onProgress === undefined) {
        return;
      }
      const done: number = Math.min(totalChunks, uploaded + resumed);
      const pct: number = totalChunks > 0 ? Math.round((done / totalChunks) * 100) : 0;
      opts.onProgress({
        stage: stage,
        uploaded: done,
        total: totalChunks,
        percent: pct,
        resumed: resumed
      });
    };
    report('uploading');
    const f = fileIo.openSync(opts.localPath, fileIo.OpenMode.READ_ONLY);
    try {
      const fileSize: number = fileIo.statSync(f.fd).size;
      if (fileSize !== opts.bytes) {
        throw new ScanSessionError(0, 'SIZE_MISMATCH',
          `本地片段大小与声明不一致（文件 ${fileSize} 字节，声明 ${opts.bytes} 字节）`);
      }
      let remain: number = opts.bytes;
      let index: number = 0;
      while (remain > 0) {
        const want: number = Math.min(chunkSize, remain);
        const ab: ArrayBuffer = new ArrayBuffer(want);
        let got: number = 0;
        while (got < want) {
          const part: ArrayBuffer = new ArrayBuffer(want - got);
          const n: number = fileIo.readSync(f.fd, part, { length: want - got });
          if (n <= 0) {
            break;
          }
          new Uint8Array(ab).set(new Uint8Array(part, 0, n), got);
          got += n;
        }
        if (got !== want) {
          throw new ScanSessionError(0, 'FILE_READ',
            `本地片段读取不完整（块 ${index}：${got}/${want} 字节）`);
        }
        if (!received.has(index)) {
          const res: ScanChunkResult = await this.uploadChunk(uploadId, index, opts.deviceToken, ab);
          uploaded++;
          if (res.total_chunks > 0 && res.total_chunks !== totalChunks) {
            // 以服务端总块数为准仅用于日志；仍按本地对齐的块数上传
            console.warn(`[ScanSessionClient] total_chunks mismatch local=${totalChunks} server=${res.total_chunks}`);
          }
          report('uploading');
        }
        remain -= want;
        index++;
      }
    } finally {
      fileIo.closeSync(f);
    }
    report('finishing');
    const fin: ScanFragmentFinishResult = await this.fragmentFinish(uploadId, opts.deviceToken);
    return {
      fragment_id: fragId,
      upload_id: uploadId,
      bytes: opts.bytes,
      sha256: opts.sha256,
      chunks: totalChunks,
      uploaded_chunks: uploaded,
      resumed_chunks: resumed,
      status: fin.status
    };
  }
}

export const scanSessionClient: ScanSessionClient = new ScanSessionClient();

// ===== 5 秒心跳控制器 =====

export class ScanHeartbeatController {
  private timer: number = -1;
  private sessionId: string = '';
  private deviceToken: string = '';
  private provider: (() => ScanHeartbeatProgress) | null = null;
  private onResult: ((r: ScanHeartbeatResult) => void) | null = null;
  private onError: ((msg: string) => void) | null = null;
  private inFlight: boolean = false;
  private running: boolean = false;

  start(sessionId: string, deviceToken: string, provider: () => ScanHeartbeatProgress,
    onResult: (r: ScanHeartbeatResult) => void, onError: (msg: string) => void): void {
    this.stop();
    this.sessionId = sessionId;
    this.deviceToken = deviceToken;
    this.provider = provider;
    this.onResult = onResult;
    this.onError = onError;
    this.running = true;
    void this.tick();
    this.timer = setInterval((): void => {
      void this.tick();
    }, SCAN_HEARTBEAT_INTERVAL_MS);
  }

  stop(): void {
    this.running = false;
    if (this.timer !== -1) {
      clearInterval(this.timer);
      this.timer = -1;
    }
  }

  isRunning(): boolean {
    return this.running;
  }

  async tick(): Promise<void> {
    if (!this.running || this.inFlight || this.provider === null) {
      return;
    }
    const provider: () => ScanHeartbeatProgress = this.provider;
    let p: ScanHeartbeatProgress;
    try {
      p = provider();
    } catch (e) {
      return;
    }
    this.inFlight = true;
    try {
      const r: ScanHeartbeatResult = await scanSessionClient.heartbeat(
        this.sessionId, this.deviceToken, p.frames, p.phase, p.qc);
      if (this.running && this.onResult !== null) {
        this.onResult(r);
      }
    } catch (e) {
      if (this.running && this.onError !== null) {
        this.onError(scanErrorText(e as Object));
      }
    } finally {
      this.inFlight = false;
    }
  }
}
