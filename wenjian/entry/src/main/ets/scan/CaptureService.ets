// 现场采集中心服务：文件导入/哈希/Base64、图像质量分析、定位与方向、
// capture/save 上传（X-Sync-Token，不带头 Origin）、离线入 SyncQueue kind=capture、
// 本地采集索引（filesDir/captures_index.json：当前案件、检查表、最近采集）。
import { http } from '@kit.NetworkKit';
import { fileIo as fs } from '@kit.CoreFileKit';
import { util } from '@kit.ArkTS';
import { cryptoFramework } from '@kit.CryptoArchitectureKit';
import { common, abilityAccessCtrl, Permissions } from '@kit.AbilityKit';
import { image } from '@kit.ImageKit';
import { geoLocationManager } from '@kit.LocationKit';
import { sensor } from '@kit.SensorServiceKit';
import { deviceInfo } from '@kit.BasicServicesKit';
import { media } from '@kit.MediaKit';
import { camera, cameraPicker } from '@kit.CameraKit';
import { photoAccessHelper } from '@kit.MediaLibraryKit';
import { AgentConfig } from '../agent/AgentTypes';
import { agentRepo } from '../agent/AgentRepository';
import { syncAuthHeaders } from '../agent/SyncAuth';
import { syncQueue, SyncTask } from '../data/SyncQueue';
import { networkMonitor } from '../common/NetworkMonitor';
import { classifySyncFailure, parseServerErrorEnvelope } from '../data/SyncErrorLogic';
import { timeSync } from '../common/TimeSync';
import {
  ImageQualityResult,
  OrientationDeg,
  PhotoTemplateDef,
  Point2,
  SealCheckRecord,
  SealChecksResult,
  SealVerifyResult,
  buildWatermarkText,
  computeImageQuality,
  defaultPhotoTemplate,
  formatDateTime,
  orientationFromRadians,
  parseSealChecksJson,
  parseSealVerifyJson,
  parseTemplatesJson
} from './CapturePure';
import {
  DocUniformityResult,
  ExifStripMetaInput,
  analyzeDocumentUniformity,
  buildExifStripMeta,
  decideExifStrip,
  isImageMime
} from './CaptureMultiPure';
import { captureSettings } from '../common/CaptureSettings';
import { FileUtil } from '../common/FileUtil';
import { SensorSnapshotData, sensorSnapshot, sensorSnapshotToRecord } from '../common/SensorSnapshot';

export interface ExifInspectInfo {
  hasGps: boolean;
  lat: string;
  lng: string;
  error: string;
}

export interface StrippedImageResult {
  ok: boolean;
  path: string;
  fileName: string;
  mime: string;
  size: number;
  sha256: string;
  error: string;
}

export interface GpsInfo {
  lat: number;
  lng: number;
  acc: number;
}

export interface OrientationInfo {
  azimuth: number;
  pitch: number;
  roll: number;
}

export interface CaptureCaseOption {
  id: string;
  caseNo: string;
  title: string;
  status?: string;
}

export interface RecentCapture {
  id: string;
  caseId: string;
  kind: string;
  title: string;
  mime: string;
  size: number;
  sha256: string;
  at: number;
  status: string;
  code: string;
  evidenceId: string;
  localPath: string;
  captureType: string;
}

export interface ChecklistItemDef {
  key: string;
  label: string;
  target: number;
  captureType: string;
}

export interface ChecklistCategoryDef {
  key: string;
  title: string;
  items: ChecklistItemDef[];
}

export interface ChecklistState {
  checked: Record<string, boolean>;
  counts: Record<string, number>;
  /** 组照模板完成记录：templateId → 完成时间戳 */
  groups: Record<string, number>;
}

export interface TemplateFetchResult {
  ok: boolean;
  templates: PhotoTemplateDef[];
  source: string;
  error: string;
}

export interface ChecklistProgress {
  done: number;
  total: number;
  percent: number;
  allDone: boolean;
}

export const CHECKLIST_DEFS: ChecklistCategoryDef[] = [
  {
    key: 'photo',
    title: '现场照相四照',
    items: [
      { key: 'photo_azimuth', label: '方位照（2 张）', target: 2, captureType: '方位照' },
      { key: 'photo_overview', label: '概貌照', target: 1, captureType: '概貌照' },
      { key: 'photo_center', label: '中心照', target: 1, captureType: '中心照' },
      { key: 'photo_detail', label: '细目照', target: 1, captureType: '细目照' }
    ]
  },
  {
    key: 'evidence',
    title: '物证提取',
    items: [
      { key: 'ev_number', label: '物证编号', target: 1, captureType: '' },
      { key: 'ev_scale', label: '放置比例尺', target: 1, captureType: '' },
      { key: 'ev_angles', label: '多角度拍摄', target: 1, captureType: '' }
    ]
  },
  {
    key: 'document',
    title: '文档采集',
    items: [
      { key: 'doc_pages', label: '页码完整', target: 1, captureType: '' },
      { key: 'doc_clear', label: '字迹清晰', target: 1, captureType: '' },
      { key: 'doc_unblocked', label: '无遮挡反光', target: 1, captureType: '' }
    ]
  }
];

export interface CaptureUploadReq {
  caseId: string;
  kind: string;
  title: string;
  localPath: string;
  mime: string;
  fileName: string;
  meta: Record<string, Object>;
  sha256: string;
  clientId: string;
}

export interface CaptureUploadResult {
  ok: boolean;
  queued: boolean;
  status: string;
  captureId: string;
  evidenceId: string;
  code: string;
  sha256: string;
  size: number;
  message: string;
  httpStatus: number;
}

export interface MediaPickResult {
  path: string;
  fileName: string;
  mime: string;
  size: number;
  cancelled: boolean;
  message: string;
}

export interface EncodedJpeg {
  ok: boolean;
  error: string;
  jpeg: Uint8Array;
  width: number;
  height: number;
}

interface IndexData {
  selectedCaseId: string;
  selectedCaseTitle: string;
  checklist: Record<string, ChecklistState>;
  recent: RecentCapture[];
}

interface RawCaptureResponse {
  ok?: boolean;
  capture_id?: Object;
  evidence_id?: Object;
  code?: Object;
  sha256?: Object;
  size?: Object;
  message?: Object;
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

function strOf(o: Record<string, Object>, key: string): string {
  const v: Object | undefined = o[key];
  if (typeof v === 'string') {
    return v as string;
  }
  if (typeof v === 'number' || typeof v === 'boolean') {
    return `${v}`;
  }
  return '';
}

function numOf(o: Record<string, Object>, key: string, fallback: number): number {
  const v: Object | undefined = o[key];
  if (typeof v === 'number') {
    const n: number = v as number;
    return (!isNaN(n) && isFinite(n)) ? n : fallback;
  }
  if (typeof v === 'string') {
    const n: number = Number(v as string);
    return (!isNaN(n) && isFinite(n)) ? n : fallback;
  }
  return fallback;
}

function objOf(o: Record<string, Object>, key: string): Record<string, Object> | null {
  const v: Object | undefined = o[key];
  if (typeof v === 'object' && v !== null && !Array.isArray(v)) {
    return v as Record<string, Object>;
  }
  return null;
}

const CHUNK_B64: number = 522240; // 3 × 170 KB，3 的倍数
const MEDIA_DIR_NAME: string = 'captures_media';
const INDEX_FILE_NAME: string = 'captures_index.json';
const MAX_RECENT: number = 100;

export class CaptureService {
  private ctx: common.UIAbilityContext | null = null;
  private filesDir: string = '';
  private loaded: boolean = false;
  private index: IndexData = {
    selectedCaseId: '', selectedCaseTitle: '', checklist: {}, recent: []
  };
  private lastGps: GpsInfo | null = null;
  private lastOrientation: OrientationInfo | null = null;
  private locationStatus: string = '未请求';
  private orientationStatus: string = '未请求';
  /** 组照模板内存缓存：caseId → 模板列表（含来源与失败原因） */
  private templateCache: Record<string, PhotoTemplateDef[]> = {};
  private templateCacheAt: Record<string, number> = {};
  private templateSource: Record<string, string> = {};
  private templateError: Record<string, string> = {};

  async ensureInit(context: common.UIAbilityContext): Promise<void> {
    if (this.ctx === null) {
      this.ctx = context;
      this.filesDir = context.filesDir;
      this.ensureDir(`${context.filesDir}/${MEDIA_DIR_NAME}`);
    }
    if (!captureSettings.isReady()) {
      try {
        await captureSettings.ensureInit(context);
      } catch (e) { /* 设置读取失败按默认值 */ }
    }
    if (!this.loaded) {
      this.loadIndex();
      this.loaded = true;
    }
  }

  private requireFilesDir(): string {
    if (this.filesDir.length === 0) {
      throw new Error('采集服务未初始化');
    }
    return this.filesDir;
  }

  private ensureDir(dir: string): void {
    try {
      fs.statSync(dir);
    } catch (e) {
      try {
        fs.mkdirSync(dir, true);
      } catch (e2) { /* 并发创建可忽略 */ }
    }
  }

  mediaDir(): string {
    return `${this.requireFilesDir()}/${MEDIA_DIR_NAME}`;
  }

  // ===== 本地索引持久化 =====

  private indexPath(): string {
    return `${this.requireFilesDir()}/${INDEX_FILE_NAME}`;
  }

  private readTextFileSafe(p: string): string {
    try {
      if (!this.fileExists(p)) {
        return '';
      }
      const stat: fs.Stat = fs.statSync(p);
      if (stat.size <= 0) {
        return '';
      }
      const buf: ArrayBuffer = new ArrayBuffer(stat.size);
      const f: fs.File = fs.openSync(p, fs.OpenMode.READ_ONLY);
      try {
        fs.readSync(f.fd, buf);
      } finally {
        fs.closeSync(f);
      }
      const dec: util.TextDecoder = util.TextDecoder.create('utf-8');
      return dec.decodeToString(new Uint8Array(buf));
    } catch (e) {
      return '';
    }
  }

  private parseIndexText(text: string): IndexData | null {
    try {
      const obj: Record<string, Object> = JSON.parse(text) as Record<string, Object>;
      if (typeof obj !== 'object' || obj === null || Array.isArray(obj)) {
        return null;
      }
      const idx: IndexData = { selectedCaseId: '', selectedCaseTitle: '', checklist: {}, recent: [] };
      idx.selectedCaseId = strOf(obj, 'selectedCaseId');
      idx.selectedCaseTitle = strOf(obj, 'selectedCaseTitle');
      const rawCk: Record<string, Object> | null = objOf(obj, 'checklist');
      if (rawCk !== null) {
        const keys: string[] = Object.keys(rawCk);
        for (const k of keys) {
          const rec = rawCk[k];
          if (typeof rec !== 'object' || rec === null) {
            continue;
          }
          const ro: Record<string, Object> = rec as Record<string, Object>;
          const st: ChecklistState = { checked: {}, counts: {}, groups: {} };
          const rawChecked: Record<string, Object> | null = objOf(ro, 'checked');
          if (rawChecked !== null) {
            const ckeys: string[] = Object.keys(rawChecked);
            for (const ck of ckeys) {
              st.checked[ck] = rawChecked[ck] === true;
            }
          }
          const rawCounts: Record<string, Object> | null = objOf(ro, 'counts');
          if (rawCounts !== null) {
            const nkeys: string[] = Object.keys(rawCounts);
            for (const nk of nkeys) {
              st.counts[nk] = Math.max(0, Math.floor(numOf(rawCounts, nk, 0)));
            }
          }
          const rawGroups: Record<string, Object> | null = objOf(ro, 'groups');
          if (rawGroups !== null) {
            const gkeys: string[] = Object.keys(rawGroups);
            for (const gk of gkeys) {
              st.groups[gk] = Math.max(0, Math.floor(numOf(rawGroups, gk, 0)));
            }
          }
          idx.checklist[k] = st;
        }
      }
      const rawRecent: Object | undefined = obj['recent'];
      if (Array.isArray(rawRecent)) {
        for (const it of rawRecent as Object[]) {
          if (typeof it !== 'object' || it === null) {
            continue;
          }
          const ro: Record<string, Object> = it as Record<string, Object>;
          idx.recent.push({
            id: strOf(ro, 'id'),
            caseId: strOf(ro, 'caseId'),
            kind: strOf(ro, 'kind'),
            title: strOf(ro, 'title'),
            mime: strOf(ro, 'mime'),
            size: numOf(ro, 'size', 0),
            sha256: strOf(ro, 'sha256'),
            at: numOf(ro, 'at', 0),
            status: strOf(ro, 'status'),
            code: strOf(ro, 'code'),
            evidenceId: strOf(ro, 'evidenceId'),
            localPath: strOf(ro, 'localPath'),
            captureType: strOf(ro, 'captureType')
          });
        }
      }
      return idx;
    } catch (e) {
      return null;
    }
  }

  private backupDamaged(path: string): void {
    try {
      const ts: number = Date.now();
      fs.renameSync(path, `${path}.damaged-${ts}`);
    } catch (e) { /* 备份损坏文件失败不阻塞恢复 */ }
  }

  private loadIndex(): void {
    try {
      const p: string = `${this.filesDir}/${INDEX_FILE_NAME}`;
      if (!this.fileExists(p)) {
        this.index = { selectedCaseId: '', selectedCaseTitle: '', checklist: {}, recent: [] };
        return;
      }
      const text: string = this.readTextFileSafe(p);
      if (text.trim().length === 0) {
        return;
      }
      const parsed: IndexData | null = this.parseIndexText(text);
      if (parsed !== null) {
        this.index = parsed;
        return;
      }
      // 主索引损坏：备份 damaged 后尝试 .bak 恢复
      console.error('[CaptureService] index corrupted, attempting .bak recovery');
      this.backupDamaged(p);
      const bakText: string = this.readTextFileSafe(`${p}.bak`);
      if (bakText.trim().length > 0) {
        const bakParsed: IndexData | null = this.parseIndexText(bakText);
        if (bakParsed !== null) {
          this.index = bakParsed;
          // 用恢复内容重建主索引
          this.persistIndex();
          return;
        }
      }
      console.error('[CaptureService] index backup unavailable, reset to empty');
    } catch (e) {
      console.error(`[CaptureService] loadIndex failed: ${this.errText(e as Object)}`);
    }
  }

  private persistIndex(): void {
    try {
      const text: string = JSON.stringify(this.index);
      const path: string = this.indexPath();
      // 写前保留上一份有效索引为 .bak（检查点）
      try {
        if (this.fileExists(path)) {
          const prev: string = this.readTextFileSafe(path);
          if (prev.trim().length > 0 && this.parseIndexText(prev) !== null) {
            if (FileUtil.isReady()) {
              FileUtil.atomicWriteText(`${path}.bak`, prev);
            } else {
              FileUtil.writeText(`${path}.bak`, prev);
            }
          }
        }
      } catch (be) { /* 备份失败不阻塞主写入 */ }
      if (FileUtil.isReady()) {
        const ok: boolean = FileUtil.atomicWriteText(path, text);
        if (!ok) {
          console.error('[CaptureService] persistIndex atomic write failed');
        }
        return;
      }
      const enc: util.TextEncoder = new util.TextEncoder();
      const bytes: Uint8Array = enc.encodeInto(text);
      const tmp: string = `${path}.tmp`;
      const f: fs.File = fs.openSync(tmp, fs.OpenMode.READ_WRITE | fs.OpenMode.CREATE | fs.OpenMode.TRUNC);
      try {
        const ab: ArrayBuffer = new ArrayBuffer(bytes.length);
        new Uint8Array(ab).set(bytes);
        fs.writeSync(f.fd, ab);
      } finally {
        fs.closeSync(f);
      }
      try {
        fs.renameSync(tmp, path);
      } catch (re) {
        try {
          if (this.fileExists(path)) {
            fs.unlinkSync(path);
          }
          fs.renameSync(tmp, path);
        } catch (re2) {
          console.error(`[CaptureService] persist rename failed: ${this.errText(re2 as Object)}`);
        }
      }
    } catch (e) {
      console.error(`[CaptureService] persistIndex failed: ${this.errText(e as Object)}`);
    }
  }

  fileExists(path: string): boolean {
    try {
      fs.statSync(path);
      return true;
    } catch (e) {
      return false;
    }
  }

  // ===== 当前案件 =====

  getSelectedCase(): CaptureCaseOption {
    return { id: this.index.selectedCaseId, caseNo: '', title: this.index.selectedCaseTitle };
  }

  setSelectedCase(id: string, title: string): void {
    if (this.index.selectedCaseId === id && this.index.selectedCaseTitle === title) {
      return;
    }
    this.index.selectedCaseId = id;
    this.index.selectedCaseTitle = title;
    this.persistIndex();
  }

  // ===== 最近采集 =====

  getRecent(): RecentCapture[] {
    const out: RecentCapture[] = [];
    for (let i: number = 0; i < this.index.recent.length && i < 50; i++) {
      out.push(this.index.recent[i]);
    }
    return out;
  }

  private addRecent(rec: RecentCapture): void {
    const kept: RecentCapture[] = [];
    kept.push(rec);
    for (const it of this.index.recent) {
      if (it.id !== rec.id) {
        kept.push(it);
      }
    }
    this.index.recent = kept.slice(0, MAX_RECENT);
    this.persistIndex();
  }

  // ===== 检查表 =====

  getChecklist(caseId: string): ChecklistState {
    const key: string = caseId.trim().length > 0 ? caseId.trim() : '_default';
    const cur: ChecklistState | undefined = this.index.checklist[key];
    if (cur !== undefined) {
      if (cur.groups === undefined) {
        cur.groups = {};
      }
      return cur;
    }
    return { checked: {}, counts: {}, groups: {} };
  }

  private ensureChecklist(caseId: string): ChecklistState {
    const key: string = caseId.trim().length > 0 ? caseId.trim() : '_default';
    let cur: ChecklistState | undefined = this.index.checklist[key];
    if (cur === undefined) {
      cur = { checked: {}, counts: {}, groups: {} };
      this.index.checklist[key] = cur;
    }
    if (cur.groups === undefined) {
      cur.groups = {};
    }
    return cur;
  }

  toggleChecklistItem(caseId: string, itemKey: string): void {
    const st: ChecklistState = this.ensureChecklist(caseId);
    const cur: boolean = st.checked[itemKey] === true;
    st.checked[itemKey] = !cur;
    this.persistIndex();
  }

  /** 每次采集某 capture_type：累加计数，达到目标张数自动勾选 */
  recordCaptureType(caseId: string, captureType: string): void {
    const ct: string = captureType.trim();
    if (ct.length === 0) {
      return;
    }
    const st: ChecklistState = this.ensureChecklist(caseId);
    for (const cat of CHECKLIST_DEFS) {
      for (const item of cat.items) {
        if (item.captureType.length > 0 && item.captureType === ct) {
          const next: number = (st.counts[item.key] ?? 0) + 1;
          st.counts[item.key] = next;
          if (next >= item.target) {
            st.checked[item.key] = true;
          }
        }
      }
    }
    this.persistIndex();
  }

  checklistProgress(caseId: string): ChecklistProgress {
    const st: ChecklistState = this.getChecklist(caseId);
    let total: number = 0;
    let done: number = 0;
    for (const cat of CHECKLIST_DEFS) {
      for (const item of cat.items) {
        total++;
        if (st.checked[item.key] === true) {
          done++;
        }
      }
    }
    return {
      done: done, total: total,
      percent: total > 0 ? Math.round(done * 100 / total) : 0,
      allDone: total > 0 && done >= total
    };
  }

  // ===== 跨设备时间元数据（TimeSync） =====

  timeMetaFields(): Record<string, Object> {
    const offset: number = timeSync.offsetMs();
    const corrected: number = timeSync.nowMs();
    return {
      'captured_at': formatDateTime(corrected),
      'client_time_ms': Date.now(),
      'server_time_ms': corrected,
      'time_offset_ms': offset,
      'contract_version': 1
    };
  }

  /** 构造/补全 meta 的统一时间字段：captured_at 用 TimeSync 校正时间，附偏移与契约版本；
   *  若已有传感器快照则附带 meta.environment.sensor（拍照/测量等可选，不阻塞采集） */
  applyTimeMeta(meta: Record<string, Object>): void {
    const f: Record<string, Object> = this.timeMetaFields();
    meta['captured_at'] = f['captured_at'];
    meta['client_time_ms'] = f['client_time_ms'];
    meta['server_time_ms'] = f['server_time_ms'];
    meta['time_offset_ms'] = f['time_offset_ms'];
    meta['contract_version'] = 1;
    meta['perf_mode'] = captureSettings.isLowMode() ? 'low' : 'standard';
    try {
      const snap: SensorSnapshotData | null = sensorSnapshot.getCached();
      if (snap !== null) {
        const env: Record<string, Object> = {};
        const existing: Object | undefined = meta['environment'];
        if (existing !== undefined && existing !== null && typeof existing === 'object' && !Array.isArray(existing)) {
          const er: Record<string, Object> = existing as Record<string, Object>;
          const keys: string[] = Object.keys(er);
          for (const k of keys) {
            env[k] = er[k];
          }
        }
        env['sensor'] = sensorSnapshotToRecord(snap);
        meta['environment'] = env;
      }
    } catch (e) { /* 传感器快照附加失败不影响采集 */ }
  }

  // ===== 现场照相组照模板（GET /capture/templates） =====

  getCachedTemplates(caseId: string): PhotoTemplateDef[] {
    const key: string = caseId.trim().length > 0 ? caseId.trim() : '_default';
    const cur: PhotoTemplateDef[] | undefined = this.templateCache[key];
    if (cur !== undefined && cur.length > 0) {
      return cur;
    }
    return [defaultPhotoTemplate(key)];
  }

  getTemplateSource(caseId: string): string {
    const key: string = caseId.trim().length > 0 ? caseId.trim() : '_default';
    const s: string | undefined = this.templateSource[key];
    return s !== undefined ? s : '内置默认';
  }

  getTemplateError(caseId: string): string {
    const key: string = caseId.trim().length > 0 ? caseId.trim() : '_default';
    const s: string | undefined = this.templateError[key];
    return s !== undefined ? s : '';
  }

  private storeTemplateResult(key: string, templates: PhotoTemplateDef[], source: string, error: string): void {
    this.templateCache[key] = templates;
    this.templateCacheAt[key] = Date.now();
    this.templateSource[key] = source;
    this.templateError[key] = error;
  }

  /** 回退：拉取失败时使用内置默认模板，但保留失败原因供界面如实显示（不静默隐藏） */
  private templateFallback(key: string, source: string, error: string): TemplateFetchResult {
    const tpl: PhotoTemplateDef[] = [defaultPhotoTemplate(key)];
    const label: string = source.length > 0 ? source : '内置默认';
    this.storeTemplateResult(key, tpl, label, error);
    return { ok: false, templates: tpl, source: label, error: error };
  }

  /** 拉取桌面组照模板；失败/离线回退内置默认（方位 2/概貌 1/中心 1/细目 1），60s 内缓存 */
  async fetchTemplates(caseId: string, force: boolean): Promise<TemplateFetchResult> {
    const key: string = caseId.trim().length > 0 ? caseId.trim() : '_default';
    const now: number = Date.now();
    const cachedAt: number = this.templateCacheAt[key] ?? 0;
    const cached: PhotoTemplateDef[] | undefined = this.templateCache[key];
    if (!force && cached !== undefined && cached.length > 0 && now - cachedAt < 60000) {
      const src: string = this.templateSource[key] ?? '内置默认';
      const err: string = this.templateError[key] ?? '';
      return { ok: src === '桌面模板', templates: cached, source: src, error: err };
    }
    const cfg: AgentConfig = agentRepo.getConfig();
    const base: string = cfg.baseUrl.trim().replace(/\/+$/, '');
    if (base.length === 0) {
      return this.templateFallback(key, '内置默认（未配置犀照地址）', '未配置犀照地址');
    }
    if (!networkMonitor.isOnline()) {
      return this.templateFallback(key, '内置默认（离线）', '当前离线，无法拉取桌面模板');
    }
    const req: http.HttpRequest = http.createHttp();
    try {
      const url: string = `${base}/capture/templates?case_id=${encodeURIComponent(key)}`;
      const res: http.HttpResponse = await req.request(url, {
        method: http.RequestMethod.GET,
        header: syncAuthHeaders(cfg, false),
        connectTimeout: 4000,
        readTimeout: 6000,
        expectDataType: http.HttpDataType.STRING
      });
      const text: string = typeof res.result === 'string' ? res.result as string : '';
      if (res.responseCode !== 200) {
        return this.templateFallback(key, '内置默认（拉取失败）', `拉取模板失败：HTTP ${res.responseCode}`);
      }
      let jsonOk: boolean = true;
      try {
        const root: Object = JSON.parse(text) as Object;
        if (typeof root === 'object' && root !== null && !Array.isArray(root)) {
          const ro: Record<string, Object> = root as Record<string, Object>;
          if (ro['ok'] === false) {
            jsonOk = false;
          }
        }
      } catch (pe) {
        return this.templateFallback(key, '内置默认（返回非 JSON）', '桌面模板返回不是有效 JSON');
      }
      if (!jsonOk) {
        return this.templateFallback(key, '内置默认（服务端拒绝）', '服务端返回 ok=false');
      }
      const templates: PhotoTemplateDef[] = parseTemplatesJson(text, key);
      const isDefault: boolean = templates.length === 1 && templates[0].isDefault;
      if (isDefault) {
        return this.templateFallback(key, '内置默认（桌面无模板）', '桌面未返回有效模板，已使用内置默认');
      }
      this.storeTemplateResult(key, templates, '桌面模板', '');
      return { ok: true, templates: templates, source: '桌面模板', error: '' };
    } catch (e) {
      return this.templateFallback(key, '内置默认（网络异常）', `拉取模板失败：${this.errText(e as Object)}`);
    } finally {
      req.destroy();
    }
  }

  /** 当前案件按 capture_type 的本地计数（检查表 counts 与本地最近采集取较大值，范围为“本机”） */
  captureTypeCounts(caseId: string): Record<string, number> {
    const out: Record<string, number> = {};
    const st: ChecklistState = this.getChecklist(caseId);
    for (const cat of CHECKLIST_DEFS) {
      for (const item of cat.items) {
        if (item.captureType.length > 0) {
          const c: number = st.counts[item.key] ?? 0;
          const prev: number = out[item.captureType] ?? 0;
          if (c > prev) {
            out[item.captureType] = c;
          }
        }
      }
    }
    const recentCounts: Record<string, number> = {};
    for (const rec of this.index.recent) {
      if (rec.captureType.length === 0) {
        continue;
      }
      if (caseId.trim().length > 0 && rec.caseId !== caseId.trim()) {
        continue;
      }
      recentCounts[rec.captureType] = (recentCounts[rec.captureType] ?? 0) + 1;
    }
    const rkeys: string[] = Object.keys(recentCounts);
    for (const rk of rkeys) {
      const prev: number = out[rk] ?? 0;
      if (recentCounts[rk] > prev) {
        out[rk] = recentCounts[rk];
      }
    }
    return out;
  }

  /** 组照模板完成记录（本地持久化到检查表状态 groups） */
  recordGroupCompleted(caseId: string, templateId: string): number {
    const st: ChecklistState = this.ensureChecklist(caseId);
    const ts: number = Date.now();
    st.groups[templateId] = ts;
    this.persistIndex();
    return ts;
  }

  getGroupCompletedAt(caseId: string, templateId: string): number {
    const st: ChecklistState = this.getChecklist(caseId);
    return st.groups[templateId] ?? 0;
  }

  // ===== 封签/扣押清单核对（POST /capture/seal/verify、GET /capture/seal/checks） =====

  async sealVerify(caseId: string, scannedCodes: string[], note: string): Promise<SealVerifyResult> {
    const fail = (msg: string): SealVerifyResult => {
      return {
        ok: false, checkId: '', expectedCount: 0, scannedCount: 0, matched: [], missing: [],
        unexpected: [], conclusion: '', error: msg
      };
    };
    const cid: string = caseId.trim();
    if (cid.length === 0) {
      return fail('请先选择关联案件');
    }
    if (scannedCodes.length === 0) {
      return fail('请先扫码或输入至少一个封签条码');
    }
    const cfg: AgentConfig = agentRepo.getConfig();
    const base: string = cfg.baseUrl.trim().replace(/\/+$/, '');
    if (base.length === 0) {
      return fail('未配置犀照地址');
    }
    if (!networkMonitor.isOnline()) {
      return fail('当前离线，无法进行封签核对');
    }
    const body: Record<string, Object> = {
      'case_id': cid,
      'scanned_codes': scannedCodes
    };
    const n: string = note.trim();
    if (n.length > 0) {
      body['note'] = n;
    }
    const req: http.HttpRequest = http.createHttp();
    try {
      const res: http.HttpResponse = await req.request(`${base}/capture/seal/verify`, {
        method: http.RequestMethod.POST,
        header: syncAuthHeaders(cfg, true),
        extraData: JSON.stringify(body),
        connectTimeout: 8000,
        readTimeout: 15000,
        expectDataType: http.HttpDataType.STRING
      });
      const text: string = typeof res.result === 'string' ? res.result as string : '';
      if (res.responseCode < 200 || res.responseCode >= 300) {
        let msg: string = '';
        try {
          msg = parseServerErrorEnvelope(text).message;
        } catch (pe) {
          msg = '';
        }
        return fail(`封签核对失败（HTTP ${res.responseCode}）${msg.length > 0 ? '：' + msg : ''}`);
      }
      const parsed: SealVerifyResult = parseSealVerifyJson(text);
      if (!parsed.ok && parsed.error.indexOf('失败') < 0 && parsed.error.indexOf('JSON') < 0) {
        parsed.error = `封签核对失败：${parsed.error}`;
      }
      return parsed;
    } catch (e) {
      return fail(`封签核对网络异常：${this.errText(e as Object)}`);
    } finally {
      req.destroy();
    }
  }

  async sealChecks(caseId: string): Promise<SealChecksResult> {
    const cid: string = caseId.trim();
    if (cid.length === 0) {
      return { ok: false, checks: [], error: '请先选择关联案件' };
    }
    const cfg: AgentConfig = agentRepo.getConfig();
    const base: string = cfg.baseUrl.trim().replace(/\/+$/, '');
    if (base.length === 0) {
      return { ok: false, checks: [], error: '未配置犀照地址' };
    }
    if (!networkMonitor.isOnline()) {
      return { ok: false, checks: [], error: '当前离线，无法查询核对历史' };
    }
    const req: http.HttpRequest = http.createHttp();
    try {
      const url: string = `${base}/capture/seal/checks?case_id=${encodeURIComponent(cid)}`;
      const res: http.HttpResponse = await req.request(url, {
        method: http.RequestMethod.GET,
        header: syncAuthHeaders(cfg, false),
        connectTimeout: 6000,
        readTimeout: 10000,
        expectDataType: http.HttpDataType.STRING
      });
      const text: string = typeof res.result === 'string' ? res.result as string : '';
      if (res.responseCode < 200 || res.responseCode >= 300) {
        let msg: string = '';
        try {
          msg = parseServerErrorEnvelope(text).message;
        } catch (pe) {
          msg = '';
        }
        return {
          ok: false, checks: [],
          error: `查询核对历史失败（HTTP ${res.responseCode}）${msg.length > 0 ? '：' + msg : ''}`
        };
      }
      const parsed: SealChecksResult = parseSealChecksJson(text);
      if (!parsed.ok && parsed.error.indexOf('失败') < 0) {
        parsed.error = `查询核对历史失败：${parsed.error}`;
      }
      return parsed;
    } catch (e) {
      return { ok: false, checks: [], error: `查询核对历史网络异常：${this.errText(e as Object)}` };
    } finally {
      req.destroy();
    }
  }

  // ===== 文件工具 =====

  private errText(e: Object): string {
    if (e instanceof Error) {
      const m: string = (e as Error).message;
      return m.length > 0 ? m : (e as Error).name;
    }
    try {
      return JSON.stringify(e);
    } catch (er) {
      return `${e}`;
    }
  }

  fileSize(path: string): number {
    try {
      return fs.statSync(path).size;
    } catch (e) {
      return 0;
    }
  }

  /** 真实 SHA256：分段读取文件（不整文件读入内存） */
  async sha256File(path: string): Promise<string> {
    const md: cryptoFramework.Md = cryptoFramework.createMd('SHA256');
    const f: fs.File = fs.openSync(path, fs.OpenMode.READ_ONLY);
    try {
      const size: number = fs.statSync(f.fd).size;
      let remain: number = size;
      const READ_CHUNK: number = 512 * 1024;
      while (remain > 0) {
        const want: number = Math.min(READ_CHUNK, remain);
        const ab: ArrayBuffer = new ArrayBuffer(want);
        let got: number = 0;
        while (got < want) {
          const part: ArrayBuffer = new ArrayBuffer(want - got);
          const n: number = fs.readSync(f.fd, part, { length: want - got });
          if (n <= 0) {
            break;
          }
          new Uint8Array(ab).set(new Uint8Array(part, 0, n), got);
          got += n;
        }
        if (got <= 0) {
          break;
        }
        const view: Uint8Array = got === want ? new Uint8Array(ab) : new Uint8Array(ab).slice(0, got);
        await md.update({ data: view });
        remain -= got;
      }
    } finally {
      fs.closeSync(f);
    }
    const out: cryptoFramework.DataBlob = await md.digest();
    return bytesToHex(out.data);
  }

  async sha256Text(text: string): Promise<string> {
    const enc: util.TextEncoder = new util.TextEncoder();
    const bytes: Uint8Array = enc.encodeInto(text);
    const md: cryptoFramework.Md = cryptoFramework.createMd('SHA256');
    await md.update({ data: bytes });
    const out: cryptoFramework.DataBlob = await md.digest();
    return bytesToHex(out.data);
  }

  /** 读文件分块 Base64（块长取 3 的倍数，可直接拼接） */
  async saveFilePayloadToBase64(path: string): Promise<string> {
    const b64: util.Base64Helper = new util.Base64Helper();
    const f: fs.File = fs.openSync(path, fs.OpenMode.READ_ONLY);
    let out: string = '';
    try {
      const size: number = fs.statSync(f.fd).size;
      let remain: number = size;
      while (remain > 0) {
        const want: number = Math.min(CHUNK_B64, remain);
        const ab: ArrayBuffer = new ArrayBuffer(want);
        let got: number = 0;
        while (got < want) {
          const part: ArrayBuffer = new ArrayBuffer(want - got);
          const n: number = fs.readSync(f.fd, part, { length: want - got });
          if (n <= 0) {
            break;
          }
          new Uint8Array(ab).set(new Uint8Array(part, 0, n), got);
          got += n;
        }
        if (got <= 0) {
          break;
        }
        const view: Uint8Array = got === want ? new Uint8Array(ab) : new Uint8Array(ab).slice(0, got);
        out += b64.encodeToStringSync(view);
        remain -= got;
      }
    } finally {
      fs.closeSync(f);
    }
    return out;
  }

  /** 将 picker/相机返回的 URI 真实拷贝到应用沙箱，返回本地绝对路径 */
  async importUriToSandbox(uri: string, prefix: string, fallbackExt: string): Promise<string> {
    const dir: string = this.mediaDir();
    const ext: string = this.extFromUri(uri, fallbackExt);
    const dest: string = `${dir}/${prefix}_${Date.now()}.${ext}`;
    const src: fs.File = fs.openSync(uri, fs.OpenMode.READ_ONLY);
    let dst: fs.File | null = null;
    try {
      dst = fs.openSync(dest, fs.OpenMode.READ_WRITE | fs.OpenMode.CREATE | fs.OpenMode.TRUNC);
      const CHUNK: number = 512 * 1024;
      while (true) {
        const buf: ArrayBuffer = new ArrayBuffer(CHUNK);
        const n: number = fs.readSync(src.fd, buf, { length: CHUNK });
        if (n <= 0) {
          break;
        }
        const piece: ArrayBuffer = n === CHUNK ? buf : buf.slice(0, n);
        fs.writeSync(dst.fd, piece);
      }
    } finally {
      try {
        fs.closeSync(src);
      } catch (e) { /* ignore */ }
      if (dst !== null) {
        try {
          fs.closeSync(dst);
        } catch (e2) { /* ignore */ }
      }
    }
    if (!this.fileExists(dest) || this.fileSize(dest) <= 0) {
      throw new Error('导入文件失败：拷贝后文件为空');
    }
    return dest;
  }

  private extFromUri(uriOrName: string, fallback: string): string {
    let s: string = uriOrName;
    const q: number = s.indexOf('?');
    if (q >= 0) {
      s = s.substring(0, q);
    }
    const slash: number = Math.max(s.lastIndexOf('/'), s.lastIndexOf('\\'));
    if (slash >= 0) {
      s = s.substring(slash + 1);
    }
    const dot: number = s.lastIndexOf('.');
    if (dot >= 0 && dot < s.length - 1) {
      const ext: string = s.substring(dot + 1).toLowerCase();
      if (ext.length >= 1 && ext.length <= 6 && /^[a-z0-9]+$/.test(ext)) {
        return ext;
      }
    }
    return fallback;
  }

  fileNameOf(pathOrUri: string): string {
    let s: string = pathOrUri;
    const q: number = s.indexOf('?');
    if (q >= 0) {
      s = s.substring(0, q);
    }
    const slash: number = Math.max(s.lastIndexOf('/'), s.lastIndexOf('\\'));
    return slash >= 0 ? s.substring(slash + 1) : s;
  }

  /** 读取文件头魔数判断 MIME（真实字节，不靠猜） */
  mimeOfFile(path: string): string {
    try {
      const head: ArrayBuffer = new ArrayBuffer(16);
      const f: fs.File = fs.openSync(path, fs.OpenMode.READ_ONLY);
      let n: number = 0;
      try {
        n = fs.readSync(f.fd, head, { length: 16 });
      } finally {
        fs.closeSync(f);
      }
      const b: Uint8Array = new Uint8Array(head, 0, Math.max(0, n));
      if (b.length >= 3 && b[0] === 0xFF && b[1] === 0xD8 && b[2] === 0xFF) {
        return 'image/jpeg';
      }
      if (b.length >= 8 && b[0] === 0x89 && b[1] === 0x50 && b[2] === 0x4E && b[3] === 0x47) {
        return 'image/png';
      }
      if (b.length >= 2 && b[0] === 0x42 && b[1] === 0x4D) {
        return 'image/bmp';
      }
      if (b.length >= 4 && b[0] === 0x25 && b[1] === 0x50 && b[2] === 0x44 && b[3] === 0x46) {
        return 'application/pdf';
      }
      if (b.length >= 12 && b[4] === 0x66 && b[5] === 0x74 && b[6] === 0x79 && b[7] === 0x70) {
        const brand: string = String.fromCharCode(b[8], b[9], b[10], b[11]);
        if (brand.indexOf('hev') >= 0 || brand.indexOf('mif') >= 0) {
          return 'image/heic';
        }
        if (brand.indexOf('qt') >= 0) {
          return 'video/quicktime';
        }
        return 'video/mp4';
      }
      if (b.length >= 8 && b[0] === 0x89 && b[1] === 0x50) {
        return 'image/png';
      }
      const ext: string = this.extFromUri(path, '');
      const byExt: string = this.mimeByExt(ext);
      if (byExt.length > 0) {
        return byExt;
      }
      return 'application/octet-stream';
    } catch (e) {
      return 'application/octet-stream';
    }
  }

  mimeByExt(ext: string): string {
    const e: string = ext.toLowerCase();
    if (e === 'jpg' || e === 'jpeg') {
      return 'image/jpeg';
    }
    if (e === 'png') {
      return 'image/png';
    }
    if (e === 'heic' || e === 'heif') {
      return 'image/heic';
    }
    if (e === 'mp4' || e === 'm4v') {
      return 'video/mp4';
    }
    if (e === 'mov') {
      return 'video/quicktime';
    }
    if (e === 'pdf') {
      return 'application/pdf';
    }
    if (e === 'txt') {
      return 'text/plain';
    }
    return '';
  }

  // ===== 系统能力：选图/拍照/选视频/拍视频 =====

  async pickImageFromGallery(): Promise<MediaPickResult> {
    const empty: MediaPickResult = { path: '', fileName: '', mime: '', size: 0, cancelled: true, message: '' };
    try {
      const options = new photoAccessHelper.PhotoSelectOptions();
      options.MIMEType = photoAccessHelper.PhotoViewMIMETypes.IMAGE_TYPE;
      options.maxSelectNumber = 1;
      const picker = new photoAccessHelper.PhotoViewPicker();
      const res: photoAccessHelper.PhotoSelectResult = await picker.select(options);
      const uris: Array<string> = res.photoUris;
      if (uris === undefined || uris.length === 0) {
        return empty;
      }
      const uri: string = uris[0];
      const local: string = await this.importUriToSandbox(uri, 'img', 'jpg');
      const mime: string = this.mimeOfFile(local);
      return { path: local, fileName: this.fileNameOf(local), mime: mime, size: this.fileSize(local), cancelled: false, message: '' };
    } catch (e) {
      return { path: '', fileName: '', mime: '', size: 0, cancelled: true, message: `选择图片失败：${this.errText(e as Object)}` };
    }
  }

  async capturePhotoByCamera(): Promise<MediaPickResult> {
    const empty: MediaPickResult = { path: '', fileName: '', mime: '', size: 0, cancelled: true, message: '' };
    if (this.ctx === null) {
      empty.message = '采集服务未初始化';
      return empty;
    }
    try {
      const profile: cameraPicker.PickerProfile = {
        cameraPosition: camera.CameraPosition.CAMERA_POSITION_BACK
      };
      const res: cameraPicker.PickerResult = await cameraPicker.pick(this.ctx as common.UIAbilityContext,
        [cameraPicker.PickerMediaType.PHOTO], profile);
      if (res.resultCode !== 0 || res.resultUri === undefined || res.resultUri.length === 0) {
        return empty;
      }
      const local: string = await this.importUriToSandbox(res.resultUri, 'shot', 'jpg');
      const mime: string = this.mimeOfFile(local);
      return { path: local, fileName: this.fileNameOf(local), mime: mime, size: this.fileSize(local), cancelled: false, message: '' };
    } catch (e) {
      return { path: '', fileName: '', mime: '', size: 0, cancelled: true, message: `相机拍照失败：${this.errText(e as Object)}` };
    }
  }

  /** 从相册一次选择多张图片（用于文档连拍成卷） */
  async pickImagesFromGallery(maxCount: number): Promise<MediaPickResult[]> {
    const out: MediaPickResult[] = [];
    try {
      const options = new photoAccessHelper.PhotoSelectOptions();
      options.MIMEType = photoAccessHelper.PhotoViewMIMETypes.IMAGE_TYPE;
      options.maxSelectNumber = Math.max(1, Math.min(9, maxCount));
      const picker = new photoAccessHelper.PhotoViewPicker();
      const res: photoAccessHelper.PhotoSelectResult = await picker.select(options);
      const uris: Array<string> = res.photoUris;
      if (uris === undefined || uris.length === 0) {
        return out;
      }
      for (let i: number = 0; i < uris.length; i++) {
        try {
          const local: string = await this.importUriToSandbox(uris[i], 'doc', 'jpg');
          out.push({
            path: local, fileName: this.fileNameOf(local), mime: this.mimeOfFile(local),
            size: this.fileSize(local), cancelled: false, message: ''
          });
        } catch (e) {
          out.push({
            path: '', fileName: '', mime: '', size: 0, cancelled: true,
            message: `第 ${i + 1} 张导入失败：${this.errText(e as Object)}`
          });
        }
      }
      return out;
    } catch (e) {
      out.push({
        path: '', fileName: '', mime: '', size: 0, cancelled: true,
        message: `选择图片失败：${this.errText(e as Object)}`
      });
      return out;
    }
  }

  /** 将图片真实解码并重新编码为 JPEG（文档 PDF 嵌入用），失败如实返回 error */
  async encodeImageAsJpeg(path: string, maxSide: number): Promise<EncodedJpeg> {
    let src: image.ImageSource | null = null;
    let pm: image.PixelMap | null = null;
    try {
      src = image.createImageSource(path);
      const info: image.ImageInfo = await src.getImageInfo();
      const ow: number = info.size.width;
      const oh: number = info.size.height;
      if (ow <= 0 || oh <= 0) {
        return { ok: false, error: '无法读取图像尺寸', jpeg: new Uint8Array(0), width: 0, height: 0 };
      }
      const profile = captureSettings.profile();
      const cappedSide: number = Math.min(maxSide, profile.encode_max_side_cap);
      const scale: number = Math.min(1, cappedSide / Math.max(ow, oh));
      const dw: number = Math.max(1, Math.round(ow * scale));
      const dh: number = Math.max(1, Math.round(oh * scale));
      pm = await src.createPixelMap({ desiredSize: { width: dw, height: dh }, editable: false });
      const pi: image.ImageInfo = pm.getImageInfoSync();
      const packer: image.ImagePacker = image.createImagePacker();
      try {
        const packOpts: image.PackingOption = { format: 'image/jpeg', quality: profile.jpeg_quality };
        const data: ArrayBuffer = await packer.packToData(pm, packOpts);
        const bytes: Uint8Array = new Uint8Array(data);
        const head3: boolean = bytes.length >= 3 && bytes[0] === 0xFF && bytes[1] === 0xD8 && bytes[2] === 0xFF;
        if (!head3) {
          return { ok: false, error: '重编码结果不是有效 JPEG', jpeg: new Uint8Array(0), width: 0, height: 0 };
        }
        return { ok: true, error: '', jpeg: bytes, width: pi.size.width, height: pi.size.height };
      } finally {
        try {
          await packer.release();
        } catch (e1) { /* ignore */ }
      }
    } catch (e) {
      return { ok: false, error: `图像解码/编码失败：${this.errText(e as Object)}`, jpeg: new Uint8Array(0), width: 0, height: 0 };
    } finally {
      if (pm !== null) {
        try {
          await pm.release();
        } catch (e2) { /* ignore */ }
      }
      if (src !== null) {
        try {
          await src.release();
        } catch (e3) { /* ignore */ }
      }
    }
  }

  /** 写二进制到应用沙箱指定路径（父目录须存在） */
  writeBytesFile(path: string, bytes: Uint8Array): void {
    const f: fs.File = fs.openSync(path, fs.OpenMode.READ_WRITE | fs.OpenMode.CREATE | fs.OpenMode.TRUNC);
    try {
      // 分块写入，避免超大 ArrayBuffer 拷贝
      const CHUNK: number = 1024 * 1024;
      let off: number = 0;
      while (off < bytes.length) {
        const len: number = Math.min(CHUNK, bytes.length - off);
        const piece: Uint8Array = bytes.subarray(off, off + len);
        const ab: ArrayBuffer = new ArrayBuffer(len);
        new Uint8Array(ab).set(piece);
        fs.writeSync(f.fd, ab);
        off += len;
      }
    } finally {
      fs.closeSync(f);
    }
  }

  async pickVideoFromGallery(): Promise<MediaPickResult> {
    const empty: MediaPickResult = { path: '', fileName: '', mime: '', size: 0, cancelled: true, message: '' };
    try {
      const options = new photoAccessHelper.PhotoSelectOptions();
      options.MIMEType = photoAccessHelper.PhotoViewMIMETypes.VIDEO_TYPE;
      options.maxSelectNumber = 1;
      const picker = new photoAccessHelper.PhotoViewPicker();
      const res: photoAccessHelper.PhotoSelectResult = await picker.select(options);
      const uris: Array<string> = res.photoUris;
      if (uris === undefined || uris.length === 0) {
        return empty;
      }
      const uri: string = uris[0];
      const local: string = await this.importUriToSandbox(uri, 'vid', 'mp4');
      const mime: string = this.mimeOfFile(local);
      return { path: local, fileName: this.fileNameOf(local), mime: mime, size: this.fileSize(local), cancelled: false, message: '' };
    } catch (e) {
      return { path: '', fileName: '', mime: '', size: 0, cancelled: true, message: `选择视频失败：${this.errText(e as Object)}` };
    }
  }

  async captureVideoByCamera(): Promise<MediaPickResult> {
    const empty: MediaPickResult = { path: '', fileName: '', mime: '', size: 0, cancelled: true, message: '' };
    if (this.ctx === null) {
      empty.message = '采集服务未初始化';
      return empty;
    }
    try {
      const profile: cameraPicker.PickerProfile = {
        cameraPosition: camera.CameraPosition.CAMERA_POSITION_BACK,
        videoDuration: 60
      };
      const res: cameraPicker.PickerResult = await cameraPicker.pick(this.ctx as common.UIAbilityContext,
        [cameraPicker.PickerMediaType.VIDEO], profile);
      if (res.resultCode !== 0 || res.resultUri === undefined || res.resultUri.length === 0) {
        return empty;
      }
      const local: string = await this.importUriToSandbox(res.resultUri, 'vid', 'mp4');
      const mime: string = this.mimeOfFile(local);
      return { path: local, fileName: this.fileNameOf(local), mime: mime, size: this.fileSize(local), cancelled: false, message: '' };
    } catch (e) {
      return { path: '', fileName: '', mime: '', size: 0, cancelled: true, message: `相机录像失败：${this.errText(e as Object)}` };
    }
  }

  // ===== 真实图像质量分析（解码降采样后逐像素计算） =====

  async analyzeImageQuality(path: string): Promise<ImageQualityResult> {
    let src: image.ImageSource | null = null;
    let pm: image.PixelMap | null = null;
    try {
      src = image.createImageSource(path);
      const info: image.ImageInfo = await src.getImageInfo();
      const ow: number = info.size.width;
      const oh: number = info.size.height;
      if (ow <= 0 || oh <= 0) {
        return this.qualityFail(ow, oh, '无法读取图像尺寸');
      }
      const maxSide: number = captureSettings.profile().analysis_max_side;
      const scale: number = Math.min(1, maxSide / Math.max(ow, oh));
      const dw: number = Math.max(1, Math.round(ow * scale));
      const dh: number = Math.max(1, Math.round(oh * scale));
      pm = await src.createPixelMap({
        desiredSize: { width: dw, height: dh },
        desiredPixelFormat: image.PixelMapFormat.RGBA_8888,
        editable: false
      });
      const pi: image.ImageInfo = pm.getImageInfoSync();
      const w: number = pi.size.width;
      const h: number = pi.size.height;
      const format: image.PixelMapFormat = pi.pixelFormat;
      const byteCount: number = pm.getPixelBytesNumber();
      if (w <= 0 || h <= 0 || byteCount < w * h * 4) {
        return this.qualityFail(w, h, `像素缓冲区异常（${w}x${h}, ${byteCount} 字节）`);
      }
      const buf: ArrayBuffer = new ArrayBuffer(byteCount);
      await pm.readPixelsToBuffer(buf);
      const raw: Uint8Array = new Uint8Array(buf);
      const stride: number = pi.stride > 0 ? pi.stride : w * 4;
      let packed: Uint8Array;
      if (stride === w * 4) {
        packed = raw;
      } else {
        packed = new Uint8Array(w * h * 4);
        for (let y: number = 0; y < h; y++) {
          const srcOff: number = y * stride;
          const dstOff: number = y * w * 4;
          packed.set(raw.subarray(srcOff, srcOff + w * 4), dstOff);
        }
      }
      if (format === image.PixelMapFormat.RGBA_8888) {
        const q: ImageQualityResult = computeImageQuality(packed, w, h);
        if (q.ok) {
          q.width = ow;
          q.height = oh;
        }
        return q;
      }
      if (format === image.PixelMapFormat.BGRA_8888) {
        const swapped: Uint8Array = new Uint8Array(packed.length);
        for (let i: number = 0; i + 3 < packed.length; i += 4) {
          swapped[i] = packed[i + 2];
          swapped[i + 1] = packed[i + 1];
          swapped[i + 2] = packed[i];
          swapped[i + 3] = packed[i + 3];
        }
        const q2: ImageQualityResult = computeImageQuality(swapped, w, h);
        if (q2.ok) {
          q2.width = ow;
          q2.height = oh;
        }
        return q2;
      }
      return this.qualityFail(ow, oh, `不支持的像素格式 ${format}，无法进行质量计算`);
    } catch (e) {
      return this.qualityFail(0, 0, `图像解码失败：${this.errText(e as Object)}`);
    } finally {
      if (pm !== null) {
        try {
          await pm.release();
        } catch (e2) { /* ignore */ }
      }
      if (src !== null) {
        try {
          await src.release();
        } catch (e3) { /* ignore */ }
      }
    }
  }

  private qualityFail(w: number, h: number, msg: string): ImageQualityResult {
    return {
      ok: false, brightness: 0, sharpness: 0, width: w, height: h,
      warnings: [], summary: '', error: msg
    };
  }

  /** 解码图像为指定最长边的 PixelMap 信息（视频封面/测量取像素尺寸复用） */
  async imageDimensions(path: string): Promise<number[]> {
    let src: image.ImageSource | null = null;
    try {
      src = image.createImageSource(path);
      const info: image.ImageInfo = await src.getImageInfo();
      return [info.size.width, info.size.height];
    } catch (e) {
      return [0, 0];
    } finally {
      if (src !== null) {
        try {
          await src.release();
        } catch (e2) { /* ignore */ }
      }
    }
  }

  /** 读取视频元数据时长（毫秒）；失败返回 -1 */
  async videoDurationMs(path: string): Promise<number> {
    let ex: media.AVMetadataExtractor | null = null;
    let f: fs.File | null = null;
    try {
      ex = await media.createAVMetadataExtractor();
      f = fs.openSync(path, fs.OpenMode.READ_ONLY);
      const size: number = fs.statSync(f.fd).size;
      const src: media.AVFileDescriptor = { fd: f.fd, offset: 0, length: size };
      ex.fdSrc = src;
      const meta: media.AVMetadata = await ex.fetchMetadata();
      const raw: string = meta.duration !== undefined ? meta.duration : '';
      const n: number = Number(raw);
      if (!isNaN(n) && isFinite(n) && n > 0) {
        return n;
      }
      return -1;
    } catch (e) {
      console.warn(`[CaptureService] video metadata failed: ${this.errText(e as Object)}`);
      return -1;
    } finally {
      if (ex !== null) {
        try {
          await ex.release();
        } catch (e2) { /* ignore */ }
      }
      if (f !== null) {
        try {
          fs.closeSync(f);
        } catch (e3) { /* ignore */ }
      }
    }
  }

  /** 文书亮度均匀性/反光启发式分析（真实解码降采样像素计算） */
  async analyzeDocumentUniformityForImage(path: string): Promise<DocUniformityResult> {
    let src: image.ImageSource | null = null;
    let pm: image.PixelMap | null = null;
    try {
      src = image.createImageSource(path);
      const info: image.ImageInfo = await src.getImageInfo();
      const ow: number = info.size.width;
      const oh: number = info.size.height;
      if (ow <= 0 || oh <= 0) {
        return {
          ok: false, mean: 0, stddev: 0, cell_range: 0, dark_cell_ratio: 0, glare_ratio: 0, uniformity: 0,
          warnings: [], summary: '', error: '无法读取图像尺寸'
        };
      }
      const maxSide: number = 320;
      const scale: number = Math.min(1, maxSide / Math.max(ow, oh));
      const dw: number = Math.max(1, Math.round(ow * scale));
      const dh: number = Math.max(1, Math.round(oh * scale));
      pm = await src.createPixelMap({
        desiredSize: { width: dw, height: dh },
        desiredPixelFormat: image.PixelMapFormat.RGBA_8888,
        editable: false
      });
      const pi: image.ImageInfo = pm.getImageInfoSync();
      const w: number = pi.size.width;
      const h: number = pi.size.height;
      const byteCount: number = pm.getPixelBytesNumber();
      if (w <= 0 || h <= 0 || byteCount < w * h * 4) {
        return {
          ok: false, mean: 0, stddev: 0, cell_range: 0, dark_cell_ratio: 0, glare_ratio: 0, uniformity: 0,
          warnings: [], summary: '', error: `像素缓冲区异常（${w}x${h}, ${byteCount} 字节）`
        };
      }
      const buf: ArrayBuffer = new ArrayBuffer(byteCount);
      await pm.readPixelsToBuffer(buf);
      const raw: Uint8Array = new Uint8Array(buf);
      const stride: number = pi.stride > 0 ? pi.stride : w * 4;
      let packed: Uint8Array;
      if (stride === w * 4) {
        packed = raw;
      } else {
        packed = new Uint8Array(w * h * 4);
        for (let y: number = 0; y < h; y++) {
          const srcOff: number = y * stride;
          const dstOff: number = y * w * 4;
          packed.set(raw.subarray(srcOff, srcOff + w * 4), dstOff);
        }
      }
      if (pi.pixelFormat === image.PixelMapFormat.BGRA_8888) {
        const swapped: Uint8Array = new Uint8Array(packed.length);
        for (let i: number = 0; i + 3 < packed.length; i += 4) {
          swapped[i] = packed[i + 2];
          swapped[i + 1] = packed[i + 1];
          swapped[i + 2] = packed[i];
          swapped[i + 3] = packed[i + 3];
        }
        packed = swapped;
      }
      return analyzeDocumentUniformity(packed, w, h);
    } catch (e) {
      return {
        ok: false, mean: 0, stddev: 0, cell_range: 0, dark_cell_ratio: 0, glare_ratio: 0, uniformity: 0,
        warnings: [], summary: '', error: `文书图像解码失败：${this.errText(e as Object)}`
      };
    } finally {
      if (pm !== null) {
        try {
          await pm.release();
        } catch (e2) { /* ignore */ }
      }
      if (src !== null) {
        try {
          await src.release();
        } catch (e3) { /* ignore */ }
      }
    }
  }

  /** 读取图像 EXIF 中的 GPS 字段（仅探测，不修改原图） */
  async inspectImageExif(path: string): Promise<ExifInspectInfo> {
    let src: image.ImageSource | null = null;
    try {
      src = image.createImageSource(path);
      let lat: string = '';
      let lng: string = '';
      try {
        lat = await src.getImageProperty(image.PropertyKey.GPS_LATITUDE);
      } catch (e1) { lat = ''; }
      try {
        lng = await src.getImageProperty(image.PropertyKey.GPS_LONGITUDE);
      } catch (e2) { lng = ''; }
      let refLat: string = '';
      let refLng: string = '';
      try {
        refLat = await src.getImageProperty(image.PropertyKey.GPS_LATITUDE_REF);
      } catch (e3) { refLat = ''; }
      try {
        refLng = await src.getImageProperty(image.PropertyKey.GPS_LONGITUDE_REF);
      } catch (e4) { refLng = ''; }
      const has: boolean = lat.trim().length > 0 || lng.trim().length > 0 ||
        refLat.trim().length > 0 || refLng.trim().length > 0;
      return { hasGps: has, lat: lat, lng: lng, error: '' };
    } catch (e) {
      return { hasGps: false, lat: '', lng: '', error: this.errText(e as Object) };
    } finally {
      if (src !== null) {
        try {
          await src.release();
        } catch (e5) { /* ignore */ }
      }
    }
  }

  /** 重新解码编码为不含 EXIF/GPS 的 JPEG 副本（写入沙箱，不覆盖原图） */
  async stripExifCopy(path: string): Promise<StrippedImageResult> {
    const profile = captureSettings.profile();
    const enc: EncodedJpeg = await this.encodeImageAsJpeg(path, profile.encode_max_side_cap);
    if (!enc.ok) {
      return {
        ok: false, path: '', fileName: '', mime: 'image/jpeg', size: 0, sha256: '',
        error: enc.error.length > 0 ? enc.error : '图像重编码失败'
      };
    }
    if (enc.jpeg.length < 4) {
      return { ok: false, path: '', fileName: '', mime: 'image/jpeg', size: 0, sha256: '', error: '重编码 JPEG 为空' };
    }
    try {
      const now: number = Date.now();
      const name: string = `noexif_${now}_${Math.floor(Math.random() * 100000)}.jpg`;
      const outPath: string = `${this.mediaDir()}/${name}`;
      this.writeBytesFile(outPath, enc.jpeg);
      const sha: string = await this.sha256File(outPath);
      const size: number = this.fileSize(outPath);
      return { ok: true, path: outPath, fileName: name, mime: 'image/jpeg', size: size, sha256: sha, error: '' };
    } catch (e) {
      return {
        ok: false, path: '', fileName: '', mime: 'image/jpeg', size: 0, sha256: '',
        error: `写入无 EXIF 副本失败：${this.errText(e as Object)}`
      };
    }
  }

  // ===== 定位（LocationKit） =====

  getLocationStatus(): string {
    return this.locationStatus;
  }

  getCachedGps(): GpsInfo | null {
    return this.lastGps;
  }

  /** 请求定位权限并尝试获取当前坐标；未授权/失败返回 null，不阻塞采集 */
  async getLocation(): Promise<GpsInfo | null> {
    if (this.ctx === null) {
      this.locationStatus = '服务未初始化';
      return null;
    }
    try {
      const at: abilityAccessCtrl.AtManager = abilityAccessCtrl.createAtManager();
      const perms: Permissions[] = ['ohos.permission.APPROXIMATELY_LOCATION', 'ohos.permission.LOCATION'];
      const res = await at.requestPermissionsFromUser(this.ctx as common.UIAbilityContext, perms);
      const approxGranted: boolean = res.authResults.length > 0 && res.authResults[0] === 0;
      if (!approxGranted) {
        this.locationStatus = '未授权（位置权限被拒绝）';
        return null;
      }
      try {
        const req: geoLocationManager.CurrentLocationRequest = {
          maxAccuracy: 100,
          timeoutMs: 6000
        };
        const loc: geoLocationManager.Location = await geoLocationManager.getCurrentLocation(req);
        if (loc.latitude !== undefined && loc.longitude !== undefined) {
          this.lastGps = { lat: loc.latitude, lng: loc.longitude, acc: loc.accuracy ?? 0 };
          this.locationStatus = '已获取';
          return this.lastGps;
        }
      } catch (e1) {
        console.warn(`[CaptureService] getCurrentLocation failed: ${this.errText(e1 as Object)}`);
      }
      try {
        const last: geoLocationManager.Location = geoLocationManager.getLastLocation();
        if (last.latitude !== undefined && last.longitude !== undefined) {
          this.lastGps = { lat: last.latitude, lng: last.longitude, acc: last.accuracy ?? 0 };
          this.locationStatus = '已获取（最近一次缓存位置）';
          return this.lastGps;
        }
      } catch (e2) {
        console.warn(`[CaptureService] getLastLocation failed: ${this.errText(e2 as Object)}`);
      }
      this.locationStatus = '定位失败（室内/未开启定位服务）';
      return null;
    } catch (e) {
      this.locationStatus = `未授权或请求失败：${this.errText(e as Object)}`;
      return null;
    }
  }

  // ===== 方向传感器（SensorServiceKit ORIENTATION） =====

  getOrientationStatus(): string {
    return this.orientationStatus;
  }

  getCachedOrientation(): OrientationInfo | null {
    return this.lastOrientation;
  }

  async getOrientation(): Promise<OrientationInfo | null> {
    try {
      const deg: OrientationDeg | null = await new Promise<OrientationDeg | null>((resolve): void => {
        let done: boolean = false;
        const timer: number = setTimeout((): void => {
          if (!done) {
            done = true;
            resolve(null);
          }
        }, 2500);
        try {
          sensor.once(sensor.SensorId.ORIENTATION, (data: sensor.OrientationResponse): void => {
            if (done) {
              return;
            }
            done = true;
            clearTimeout(timer);
            resolve(orientationFromRadians(data.alpha, data.beta, data.gamma));
          });
        } catch (e) {
          if (!done) {
            done = true;
            clearTimeout(timer);
            resolve(null);
          }
        }
      });
      if (deg === null) {
        this.orientationStatus = '方向传感器不可用';
        return null;
      }
      this.lastOrientation = { azimuth: deg.azimuth, pitch: deg.pitch, roll: deg.roll };
      this.orientationStatus = '已获取';
      return this.lastOrientation;
    } catch (e) {
      this.orientationStatus = `读取失败：${this.errText(e as Object)}`;
      return null;
    }
  }

  getDeviceModel(): string {
    try {
      const m: string = deviceInfo.marketName !== undefined && deviceInfo.marketName.length > 0
        ? deviceInfo.marketName : deviceInfo.productModel;
      const brand: string = deviceInfo.brand !== undefined && deviceInfo.brand.length > 0
        ? `${deviceInfo.brand} ` : '';
      return `${brand}${m}`.trim();
    } catch (e) {
      return 'HarmonyOS 设备';
    }
  }

  // ===== 上传 capture/save + 离线队列 =====

  private copyOptionalContractFields(target: Record<string, Object>, meta: Record<string, Object>): void {
    const keys: string[] = ['ocr_fields', 'fields_confirmed', 'seal_codes', 'task_id', 'review', 'session_id'];
    for (const k of keys) {
      if (meta[k] !== undefined) {
        target[k] = meta[k];
      }
    }
  }

  private buildQueuePayload(req: CaptureUploadReq, sha: string): Record<string, Object> {
    const payload: Record<string, Object> = {
      'case_id': req.caseId,
      'kind': req.kind,
      'title': req.title,
      'mime': req.mime,
      'file_name': req.fileName,
      'local_path': req.localPath,
      'meta': req.meta,
      'sha256': sha,
      'client_id': req.clientId,
      'client_time_ms': numOf(req.meta, 'client_time_ms', Date.now()),
      'time_offset_ms': numOf(req.meta, 'time_offset_ms', 0),
      'contract_version': 1
    };
    this.copyOptionalContractFields(payload, req.meta);
    return payload;
  }

  private failResult(queued: boolean, status: string, message: string, httpStatus: number,
    sha: string, size: number): CaptureUploadResult {
    return {
      ok: false, queued: queued, status: status, captureId: '', evidenceId: '', code: '',
      sha256: sha, size: size, message: message, httpStatus: httpStatus
    };
  }

  private async removeQueuedByClientId(clientId: string): Promise<void> {
    try {
      const arr: SyncTask[] = await syncQueue.list();
      for (const t of arr) {
        if (t.kind === 'capture' && strOf(t.payload, 'client_id') === clientId) {
          await syncQueue.remove(t.id);
        }
      }
    } catch (e) { /* ignore */ }
  }

  async uploadCapture(req: CaptureUploadReq): Promise<CaptureUploadResult> {
    const title: string = req.title.trim().length > 0 ? req.title.trim() : '现场采集';
    const fileName: string = req.fileName.length > 0 ? req.fileName : this.fileNameOf(req.localPath);
    // 复制 meta 并补全契约字段（不改写调用方对象；离线入队后重传保留原 client_time_ms/time_offset_ms/captured_at）
    const metaFix: Record<string, Object> = {};
    const metaKeys: string[] = Object.keys(req.meta);
    for (const mk of metaKeys) {
      metaFix[mk] = req.meta[mk];
    }
    if (metaFix['captured_at'] === undefined) {
      metaFix['captured_at'] = formatDateTime(timeSync.nowMs());
    }
    if (metaFix['client_time_ms'] === undefined) {
      metaFix['client_time_ms'] = Date.now();
    }
    if (metaFix['time_offset_ms'] === undefined) {
      metaFix['time_offset_ms'] = timeSync.offsetMs();
    }
    if (metaFix['contract_version'] === undefined) {
      metaFix['contract_version'] = 1;
    }
    metaFix['client_id'] = req.clientId;
    const fixReq: CaptureUploadReq = {
      caseId: req.caseId, kind: req.kind, title: title, localPath: req.localPath,
      mime: req.mime, fileName: fileName, meta: metaFix, sha256: req.sha256, clientId: req.clientId
    };
    if (fixReq.caseId.trim().length === 0) {
      return this.failResult(false, 'local_error', '请先选择关联案件', 0, fixReq.sha256, 0);
    }
    if (!this.fileExists(fixReq.localPath)) {
      return this.failResult(false, 'local_error', '本地文件不存在，无法上传', 0, fixReq.sha256, 0);
    }
    const origSize: number = this.fileSize(fixReq.localPath);
    if (origSize <= 0) {
      return this.failResult(false, 'local_error', '本地文件为空，无法上传', 0, fixReq.sha256, 0);
    }
    // ===== EXIF/GPS 隐私：图片上传前按设置重新编码剥离元数据（默认开） =====
    if (isImageMime(fixReq.mime)) {
      const stripEnabled: boolean = captureSettings.isExifStripEnabled();
      const alreadyStripped: boolean = metaFix['exif_stripped'] === true;
      const decision: Record<string, Object> = decideExifStrip(stripEnabled, fixReq.mime, alreadyStripped);
      if (!alreadyStripped) {
        const exifInfo: ExifInspectInfo = await this.inspectImageExif(fixReq.localPath);
        let stripOk: boolean = false;
        let stripErr: string = '';
        if (decision['strip'] === true) {
          const st: StrippedImageResult = await this.stripExifCopy(fixReq.localPath);
          if (st.ok) {
            fixReq.localPath = st.path;
            fixReq.fileName = st.fileName;
            fixReq.mime = st.mime;
            fixReq.sha256 = st.sha256;
            stripOk = true;
            // 校验副本不再含 GPS
            const verifyInfo: ExifInspectInfo = await this.inspectImageExif(st.path);
            if (verifyInfo.hasGps) {
              stripOk = false;
              stripErr = '副本仍检测到 GPS EXIF';
            }
          } else {
            stripErr = st.error;
          }
        }
        const metaIn: ExifStripMetaInput = {
          stripEnabled: stripEnabled,
          mime: req.mime,
          gpsDetected: exifInfo.hasGps,
          stripSucceeded: stripOk,
          fallbackReason: stripErr
        };
        const exifMeta: Record<string, Object> = buildExifStripMeta(metaIn);
        const ekeys: string[] = Object.keys(exifMeta);
        for (const ek of ekeys) {
          metaFix[ek] = exifMeta[ek];
        }
        if (stripOk) {
          metaFix['gps_source'] = 'meta_only';
        }
      }
    }
    const size: number = this.fileSize(fixReq.localPath);
    if (size <= 0) {
      return this.failResult(false, 'local_error', '本地文件为空，无法上传', 0, fixReq.sha256, 0);
    }
    let sha: string = fixReq.sha256;
    if (sha.length !== 64) {
      try {
        sha = await this.sha256File(fixReq.localPath);
      } catch (e) {
        return this.failResult(false, 'local_error', `计算 SHA256 失败：${this.errText(e as Object)}`, 0, sha, size);
      }
    }
    const qPayload: Record<string, Object> = this.buildQueuePayload(fixReq, sha);
    const cfg: AgentConfig = agentRepo.getConfig();
    const base: string = cfg.baseUrl.trim().replace(/\/+$/, '');
    const captureType: string = strOf(fixReq.meta, 'capture_type');

    if (base.length === 0 || !networkMonitor.isOnline()) {
      const qid: string = await syncQueue.enqueue('capture', qPayload);
      this.recordOutcome(fixReq, sha, size, 'pending', '', '', '');
      if (fixReq.caseId.length > 0 && captureType.length > 0) {
        // 离线也计入已采集（本地文件真实存在，待联网自动回传）
        this.recordCaptureType(fixReq.caseId, captureType);
      }
      return this.failResult(true, 'pending',
        base.length === 0 ? `未配置犀照地址，已加入待同步队列（${qid}）` : `当前离线，已加入待同步队列（${qid}），联网后自动上传`,
        0, sha, size);
    }

    const reqId: string = fixReq.clientId;
    const httpReq: http.HttpRequest = http.createHttp();
    try {
      const fileBase64: string = await this.saveFilePayloadToBase64(fixReq.localPath);
      const body: Record<string, Object> = {
        'case_id': fixReq.caseId,
        'kind': fixReq.kind,
        'title': fixReq.title,
        'file_base64': fileBase64,
        'mime': fixReq.mime,
        'file_name': fixReq.fileName,
        'meta': fixReq.meta,
        'sha256': sha,
        'client_id': fixReq.clientId,
        'client_time_ms': numOf(fixReq.meta, 'client_time_ms', Date.now()),
        'time_offset_ms': numOf(fixReq.meta, 'time_offset_ms', 0),
        'contract_version': 1
      };
      this.copyOptionalContractFields(body, fixReq.meta);
      const res: http.HttpResponse = await httpReq.request(`${base}/capture/save`, {
        method: http.RequestMethod.POST,
        header: syncAuthHeaders(cfg, true),
        extraData: JSON.stringify(body),
        expectDataType: http.HttpDataType.STRING,
        connectTimeout: 8000,
        readTimeout: 20000
      });
      const code: number = res.responseCode;
      const text: string = typeof res.result === 'string' ? res.result as string : '';
      if (code === 200 || code === 201) {
        let parsed: Record<string, Object> | null = null;
        try {
          parsed = JSON.parse(text) as Record<string, Object>;
        } catch (e) {
          parsed = null;
        }
        if (parsed !== null && parsed['ok'] === true) {
          const capId: string = strOf(parsed, 'capture_id');
          const evId: string = strOf(parsed, 'evidence_id');
          const scode: string = strOf(parsed, 'code');
          const ssha: string = strOf(parsed, 'sha256');
          const ssize: number = numOf(parsed, 'size', size);
          const msg: string = strOf(parsed, 'message');
          await this.removeQueuedByClientId(reqId);
          this.recordOutcome(fixReq, ssha.length > 0 ? ssha : sha, ssize, 'synced', capId, evId, scode);
          if (captureType.length > 0) {
            this.recordCaptureType(fixReq.caseId, captureType);
          }
          return {
            ok: true, queued: false, status: 'synced', captureId: capId, evidenceId: evId,
            code: scode, sha256: ssha.length > 0 ? ssha : sha, size: ssize,
            message: msg.length > 0 ? msg : '已上传到犀照',
            httpStatus: code
          };
        }
        const msg2: string = parsed !== null ? strOf(parsed, 'message') : '';
        const failMsg: string = msg2.length > 0 ? msg2 : '服务端未返回 ok=true';
        if (parsed !== null) {
          const envCode: string = strOf(parsed, 'code');
          const dec = classifySyncFailure('capture', code, envCode, failMsg);
          if (dec.action === 'failed_manual') {
            await syncQueue.enqueueWithStatus('capture', qPayload, 'failed_manual', dec.reason);
            this.recordOutcome(fixReq, sha, size, 'failed_manual', '', '', '');
            return this.failResult(true, 'failed_manual', `上传被拒绝：${dec.reason}（已存为需人工处理）`, code, sha, size);
          }
        }
        await syncQueue.enqueue('capture', qPayload);
        this.recordOutcome(fixReq, sha, size, 'pending', '', '', '');
        return this.failResult(true, 'pending', `上传未确认：${failMsg}（已加入待同步队列）`, code, sha, size);
      }
      // 非 2xx：解析服务端错误信封，按现有分类逻辑处理
      const env = parseServerErrorEnvelope(text);
      const rawMsg: string = env.message.length > 0 ? env.message : `HTTP ${code}`;
      const dec = classifySyncFailure('capture', code, env.code, rawMsg);
      if (dec.action === 'failed_manual') {
        await syncQueue.enqueueWithStatus('capture', qPayload, 'failed_manual', dec.reason);
        this.recordOutcome(fixReq, sha, size, 'failed_manual', '', '', '');
        return this.failResult(true, 'failed_manual', `上传失败（HTTP ${code}）：${dec.reason}，已存为需人工处理`, code, sha, size);
      }
      await syncQueue.enqueue('capture', qPayload);
      this.recordOutcome(fixReq, sha, size, 'pending', '', '', '');
      const msg: string = dec.action === 'auth'
        ? '鉴权失败（HTTP 401）：请在 闻简→设置/闻简页填写桌面同步令牌（已加入待同步队列）'
        : `上传失败（HTTP ${code}）：${rawMsg}（已加入待同步队列）`;
      return this.failResult(true, 'pending', msg, code, sha, size);
    } catch (e) {
      // 网络异常/超时：入队 pending，联网自动重传
      await syncQueue.enqueue('capture', qPayload);
      this.recordOutcome(fixReq, sha, size, 'pending', '', '', '');
      return this.failResult(true, 'pending',
        `上传失败（网络异常）：${this.errText(e as Object)}，已加入待同步队列`, 0, sha, size);
    } finally {
      httpReq.destroy();
    }
  }

  private recordOutcome(req: CaptureUploadReq, sha: string, size: number, status: string,
    captureId: string, evidenceId: string, code: string): void {
    const rec: RecentCapture = {
      id: req.clientId.length > 0 ? req.clientId : `c_${Date.now()}`,
      caseId: req.caseId,
      kind: req.kind,
      title: req.title,
      mime: req.mime,
      size: size,
      sha256: sha,
      at: Date.now(),
      status: status,
      code: code.length > 0 ? code : captureId,
      evidenceId: evidenceId,
      localPath: req.localPath,
      captureType: strOf(req.meta, 'capture_type')
    };
    this.addRecent(rec);
  }

  // ===== 结果展示辅助 =====

  static resultToast(r: CaptureUploadResult): string {
    if (r.ok) {
      const idPart: string = r.code.length > 0 ? r.code : (r.captureId.length > 0 ? r.captureId : '');
      const ev: string = r.evidenceId.length > 0 ? ` · 证物 ${r.evidenceId}` : '';
      return `上传成功${idPart.length > 0 ? ' · ' + idPart : ''}${ev}`;
    }
    if (r.queued) {
      return r.status === 'failed_manual' ? `需人工处理：${r.message}` : `已加入待同步队列：${r.message}`;
    }
    return `采集失败：${r.message}`;
  }

  static makeClientId(): string {
    return `cap_${Date.now()}_${Math.floor(Math.random() * 1000000)}`;
  }

  static nowText(ts: number): string {
    return formatDateTime(ts);
  }

  static pointOf(x: number, y: number): Point2 {
    return { x: x, y: y };
  }
}

/** 统一上传结果提示文案（成功详情由调用方按工具定制） */
export interface UploadResultView {
  ok: boolean;
  warn: boolean;
  text: string;
  toast: string;
  notice: string;
}

/** 生成采集 client_id；suffix 用于同组多张区分（如 _ho1） */
export function genClientId(suffix: string = ''): string {
  return `cap_${Date.now()}_${Math.floor(Math.random() * 1000000)}${suffix}`;
}

/**
 * 构造统一的采集 meta：capture_type/device/source/watermark_text + 附加业务字段，
 * 再补全 TimeSync 时间字段、性能模式、传感器快照、GPS 与朝向缓存。
 * extra 中的同名字段优先于默认字段（不改变各工具既有 meta 结构）。
 */
export function buildCaptureMeta(caseId: string, caseLabel: string, deviceName: string,
  title: string, captureType: string, now: number, extra: Record<string, Object>): Record<string, Object> {
  const device: string = deviceName.length > 0 ? deviceName : captureService.getDeviceModel();
  const meta: Record<string, Object> = {
    'capture_type': captureType,
    'device': device,
    'source': 'harmony',
    'watermark_text': buildWatermarkText(caseLabel.length > 0 ? caseLabel : caseId,
      title, formatDateTime(now), device)
  };
  const extraKeys: string[] = Object.keys(extra);
  for (const ek of extraKeys) {
    meta[ek] = extra[ek];
  }
  captureService.applyTimeMeta(meta);
  const gps: GpsInfo | null = captureService.getCachedGps();
  if (gps !== null) {
    const g: Record<string, Object> = { 'lat': gps.lat, 'lng': gps.lng, 'acc': gps.acc };
    meta['gps'] = g;
  }
  const ori: OrientationInfo | null = captureService.getCachedOrientation();
  if (ori !== null) {
    const o: Record<string, Object> = { 'azimuth': ori.azimuth, 'pitch': ori.pitch, 'roll': ori.roll };
    meta['orientation'] = o;
  }
  return meta;
}

/** 统一解释上传结果：ok=直传成功，queued=待同步/需人工，其余=失败；okText 为成功详情文案 */
export function describeUploadResult(r: CaptureUploadResult, okText: string): UploadResultView {
  if (r.ok) {
    return {
      ok: true,
      warn: false,
      text: okText,
      toast: '上传成功',
      notice: '已上传到犀照'
    };
  }
  if (r.queued) {
    const manual: boolean = r.status === 'failed_manual';
    return {
      ok: false,
      warn: true,
      text: manual ? `需人工处理：${r.message}` : `待同步：${r.message}`,
      toast: manual ? '上传被拒绝，已存为需人工处理' : '已加入待同步队列',
      notice: manual ? '服务端拒绝，已存为需人工处理' : '已加入待同步队列，联网后自动上传'
    };
  }
  return {
    ok: false,
    warn: false,
    text: `失败：${r.message}`,
    toast: `上传失败：${r.message}`,
    notice: ''
  };
}

export const captureService: CaptureService = new CaptureService();
