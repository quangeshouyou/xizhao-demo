// 现场空间标注：与桌面犀照 Agent 的真实 HTTP 同步（无 mock）。
// 数据契约：
//   GET  {agent}/scene/annotations?case_id=...  -> { ok, annotations:[{id,case_id,evidence_id,kind,label,x,y,z,note,created_at}] }
//   POST {agent}/scene/annotation               -> { ok, annotation }
//   可选请求头 X-Sync-Token
// 2D 叠加使用归一化 x/y(0..1) 映射；若 ArkGraphics3D 可用则在 3D 场景中额外放置小球节点（见 addAnnotationMarkers），
// 3D 节点坐标只是由 x/y/z 归一化值推出的场景内近似位置，不冒充真实世界坐标。
import { http } from '@kit.NetworkKit';
import { preferences } from '@kit.ArkData';
import { agentRepo } from '../agent/AgentRepository';
import { eventBus } from '../common/EventBus';
import {
  Scene,
  Geometry,
  MeshResource,
  Material,
  UnlitMaterial,
  MaterialType,
  SphereGeometry,
  SceneResource,
  CullMode,
  Vec4
} from '@kit.ArkGraphics3D';

export type SceneAnnotationKind = 'evidence' | 'footprint' | 'tool' | 'body' | 'camera' | 'trace' |
  'vehicle' | 'weapon' | 'document' | 'photo' | 'video' | 'audio' | 'witness' |
  'measurement' | 'trajectory' | 'sensor' | 'reconstruction' | 'voiceprint' |
  'fingerprint' | 'dna' | 'blood' | 'drug' | 'money' | 'phone' | 'computer' | 'other';

export interface SceneAnnotation {
  id: string;
  case_id: string;
  evidence_id: string;
  kind: string;
  label: string;
  x: number;
  y: number;
  z: number;
  note: string;
  created_at: string;
}

export interface SceneAnnotationDraft {
  case_id: string;
  evidence_id: string;
  kind: string;
  label: string;
  x: number;
  y: number;
  z: number;
  note: string;
  uid?: string;
  client_id?: string;
}

export interface SceneAnnotationKindOption {
  value: string;
  label: string;
  color: string;
}

export interface EvidenceOption {
  id: string;
  label: string;
}

export const DEFAULT_AGENT_BASE_URL: string = 'http://192.168.200.18:8766';

export const SCENE_ANNOTATION_KINDS: SceneAnnotationKindOption[] = [
  { value: 'evidence', label: '证据', color: '#F59E0B' },
  { value: 'footprint', label: '足迹', color: '#06B6D4' },
  { value: 'tool', label: '工具', color: '#8B5CF6' },
  { value: 'body', label: '尸体', color: '#EF4444' },
  { value: 'camera', label: '摄像头', color: '#10B981' },
  { value: 'trace', label: '痕迹', color: '#EC4899' },
  { value: 'vehicle', label: '车辆', color: '#3B82F6' },
  { value: 'weapon', label: '凶器/武器', color: '#DC2626' },
  { value: 'document', label: '文书/卷宗', color: '#0EA5E9' },
  { value: 'photo', label: '现场照片', color: '#F97316' },
  { value: 'video', label: '视频/监控', color: '#14B8A6' },
  { value: 'audio', label: '音频/录音', color: '#A855F7' },
  { value: 'witness', label: '证人/人员', color: '#22C55E' },
  { value: 'measurement', label: '测量', color: '#EAB308' },
  { value: 'trajectory', label: '轨迹', color: '#6366F1' },
  { value: 'sensor', label: '传感器', color: '#0891B2' },
  { value: 'reconstruction', label: '重建模型', color: '#7C3AED' },
  { value: 'voiceprint', label: '声纹', color: '#DB2777' },
  { value: 'fingerprint', label: '指纹', color: '#CA8A04' },
  { value: 'dna', label: 'DNA', color: '#16A34A' },
  { value: 'blood', label: '血迹', color: '#B91C1C' },
  { value: 'drug', label: '毒品/药物', color: '#9333EA' },
  { value: 'money', label: '资金/财物', color: '#D97706' },
  { value: 'phone', label: '手机/通讯', color: '#0284C7' },
  { value: 'computer', label: '电脑/电子数据', color: '#475569' },
  { value: 'other', label: '其他', color: '#64748B' }
];

export function normalizeAnnotationKind(kind: string): string {
  const k: string = kind.trim().toLowerCase();
  for (const opt of SCENE_ANNOTATION_KINDS) {
    if (opt.value === k) {
      return k;
    }
  }
  return 'other';
}

export function annotationKindLabel(kind: string): string {
  const k: string = normalizeAnnotationKind(kind);
  for (const opt of SCENE_ANNOTATION_KINDS) {
    if (opt.value === k) {
      return opt.label;
    }
  }
  return '其他';
}

export function annotationKindColor(kind: string): string {
  const k: string = normalizeAnnotationKind(kind);
  for (const opt of SCENE_ANNOTATION_KINDS) {
    if (opt.value === k) {
      return opt.color;
    }
  }
  return '#64748B';
}

export function clamp01(n: number): number {
  if (isNaN(n)) {
    return 0.5;
  }
  if (n < 0) {
    return 0;
  }
  if (n > 1) {
    return 1;
  }
  return n;
}

/** 标注创建时间的可读显示；解析失败时保留原始文本 */
export function formatAnnotationTime(raw: string): string {
  const s: string = raw.trim();
  if (s.length === 0) {
    return '';
  }
  let ms: number = NaN;
  if (/^\d+$/.test(s)) {
    ms = Number(s);
    if (ms > 0 && ms < 100000000000) {
      ms = ms * 1000;
    }
  } else {
    ms = Date.parse(s);
  }
  if (isNaN(ms) || ms <= 0) {
    return s.length > 19 ? s.substring(0, 19) : s;
  }
  const d: Date = new Date(ms);
  const p2 = (n: number): string => n < 10 ? `0${n}` : `${n}`;
  return `${d.getMonth() + 1}/${d.getDate()} ${p2(d.getHours())}:${p2(d.getMinutes())}`;
}

export class AnnotationError extends Error {
  code: string;

  constructor(code: string, message: string) {
    super(message);
    this.code = code;
    this.name = 'AnnotationError';
  }
}

export function annotationErrorMessage(e: Object): string {
  if (e instanceof AnnotationError) {
    return e.message;
  }
  if (e instanceof Error) {
    const m: string = e.message;
    return m.length > 0 ? m : '未知错误';
  }
  try {
    const s: string = JSON.stringify(e);
    return s.length > 0 ? s : '未知错误';
  } catch (err) {
    return '未知错误';
  }
}

const STORE_NAME: string = 'xizhao_scene';
const KEY_AGENT_BASE: string = 'agent_base_url';
const KEY_AGENT_TOKEN: string = 'agent_sync_token';

interface AgentHeaders {
  'Content-Type'?: string;
  'Accept'?: string;
  'X-Sync-Token'?: string;
}

interface AnnotationPayload {
  case_id: string;
  evidence_id?: string;
  kind: string;
  label: string;
  x: number;
  y: number;
  z: number;
  note: string;
  uid?: string;
  client_id?: string;
}

function trimSlash(url: string): string {
  let end: number = url.length;
  while (end > 0 && url.charAt(end - 1) === '/') {
    end--;
  }
  return url.substring(0, end);
}

function getString(o: Record<string, Object>, keys: string[]): string {
  for (const key of keys) {
    const v: Object = o[key];
    if (typeof v === 'string') {
      const s: string = (v as string).trim();
      if (s.length > 0) {
        return s;
      }
    }
  }
  return '';
}

function getRawString(o: Record<string, Object>, keys: string[]): string {
  for (const key of keys) {
    const v: Object = o[key];
    if (typeof v === 'string') {
      return v as string;
    }
    if (typeof v === 'number') {
      return `${v as number}`;
    }
  }
  return '';
}

function getNumberOr(o: Record<string, Object>, keys: string[], fallback: number): number {
  for (const key of keys) {
    const v: Object = o[key];
    if (typeof v === 'number') {
      const n: number = v as number;
      if (!isNaN(n)) {
        return n;
      }
    }
    if (typeof v === 'string') {
      const s: string = (v as string).trim();
      if (s.length > 0) {
        const n: number = Number(s);
        if (!isNaN(n)) {
          return n;
        }
      }
    }
  }
  return fallback;
}

function extractErrorText(text: string): string {
  if (text.length === 0) {
    return '';
  }
  try {
    const root: Record<string, Object> = JSON.parse(text) as Record<string, Object>;
    const direct: string = getString(root, ['message', 'error', 'detail', 'msg']);
    if (direct.length > 0) {
      return direct.substring(0, 240);
    }
  } catch (e) {
    // 非 JSON 错误体
  }
  return text.substring(0, 240);
}

function httpMessage(code: number, detail: string): string {
  const tail: string = detail.length > 0 ? `：${detail}` : '';
  if (code === 400) {
    return `标注服务拒绝了请求参数（HTTP 400）${tail}`;
  }
  if (code === 401 || code === 403) {
    return `标注服务鉴权失败（HTTP ${code}），请检查 X-Sync-Token${tail}`;
  }
  if (code === 404) {
    return `标注接口不存在（HTTP 404），请检查 Agent 地址${tail}`;
  }
  if (code >= 500) {
    return `Agent 标注服务端错误（HTTP ${code}）${tail}`;
  }
  return `标注请求失败（HTTP ${code}）${tail}`;
}

/** Agent 标注服务客户端：持久化 base url / token，真实 HTTP 请求。 */
export class AgentAnnotationService {
  private store: preferences.Preferences | null = null;
  private initializing: Promise<void> | null = null;
  private baseUrl: string = DEFAULT_AGENT_BASE_URL;
  private syncToken: string = '';
  private ctx: Context | null = null;
  private configBound: boolean = false;

  async ensureInit(context: Context): Promise<void> {
    this.ctx = context;
    if (this.store !== null) {
      return;
    }
    if (this.initializing !== null) {
      await this.initializing;
      return;
    }
    this.initializing = this.doInit(context);
    try {
      await this.initializing;
    } finally {
      this.initializing = null;
    }
  }

  private bindConfigEvents(): void {
    if (this.configBound) {
      return;
    }
    this.configBound = true;
    eventBus.on('agent.config.changed', (): void => {
      const c = agentRepo.getConfig();
      this.syncToken = c.token.trim();
      const b: string = trimSlash(c.baseUrl.trim());
      if (b.length > 0) {
        this.baseUrl = b;
      }
    });
  }

  private async doInit(context: Context): Promise<void> {
    // 统一配置：犀照地址与同步令牌只保存在 agentRepo（设置 → 同步与令牌）
    this.ctx = context;
    try { await agentRepo.ensureInit(context); } catch (e) { /* ignore */ }
    this.bindConfigEvents();
  }

  getBaseUrl(): string {
    return trimSlash(agentRepo.getConfig().baseUrl.trim());
  }

  getSyncToken(): string {
    return agentRepo.getConfig().token.trim();
  }

  isConfigured(): boolean {
    return this.getBaseUrl().length > 0;
  }

  /** 兼容旧调用：写入统一配置 */
  async saveConfig(baseUrl: string, syncToken: string): Promise<void> {
    await agentRepo.saveConfig(baseUrl, syncToken);
  }

  private requireBase(): string {
    const base: string = this.getBaseUrl();
    if (base.length === 0) {
      throw new AnnotationError('ANNOTATION_NOT_CONFIGURED', '未配置 Agent 标注服务地址');
    }
    const lower: string = base.toLowerCase();
    if (!lower.startsWith('http://') && !lower.startsWith('https://')) {
      throw new AnnotationError('ANNOTATION_INVALID_URL', 'Agent 标注服务地址必须以 http:// 或 https:// 开头');
    }
    return base;
  }

  private headers(json: boolean): AgentHeaders {
    const token: string = this.getSyncToken();
    if (json) {
      if (token.length > 0) {
        return { 'Content-Type': 'application/json', 'Accept': 'application/json', 'X-Sync-Token': token };
      }
      return { 'Content-Type': 'application/json', 'Accept': 'application/json' };
    }
    if (token.length > 0) {
      return { 'Accept': 'application/json', 'X-Sync-Token': token };
    }
    return { 'Accept': 'application/json' };
  }

  private networkError(e: Object): AnnotationError {
    if (e instanceof AnnotationError) {
      return e;
    }
    return new AnnotationError('ANNOTATION_NETWORK',
      `连接 Agent 标注服务失败：${annotationErrorMessage(e)}。请检查服务地址、网络与同步令牌。`);
  }

  private normalizeOne(item: Object, fallbackCaseId: string): SceneAnnotation | null {
    if (typeof item !== 'object' || item === null) {
      return null;
    }
    const o: Record<string, Object> = item as Record<string, Object>;
    const label: string = getString(o, ['label', 'name', 'title']);
    return {
      id: getString(o, ['id', 'annotation_id']),
      case_id: getString(o, ['case_id', 'caseId', 'case_no']) || fallbackCaseId,
      evidence_id: getString(o, ['evidence_id', 'evidenceId']),
      kind: normalizeAnnotationKind(getString(o, ['kind', 'type'])),
      label: label,
      x: clamp01(getNumberOr(o, ['x'], 0.5)),
      y: clamp01(getNumberOr(o, ['y'], 0.5)),
      z: clamp01(getNumberOr(o, ['z'], 0.5)),
      note: getRawString(o, ['note', 'remark', 'description']),
      created_at: getRawString(o, ['created_at', 'createdAt', 'create_time', 'time'])
    };
  }

  /** 拉取某案件的真实空间标注 */
  async list(caseId: string): Promise<SceneAnnotation[]> {
    const base: string = this.requireBase();
    const cid: string = caseId.trim();
    if (cid.length === 0) {
      throw new AnnotationError('ANNOTATION_NO_CASE', '请先填写关联案件编号');
    }
    const url: string = `${base}/scene/annotations?case_id=${encodeURIComponent(cid)}`;
    const req: http.HttpRequest = http.createHttp();
    try {
      const res: http.HttpResponse = await req.request(url, {
        method: http.RequestMethod.GET,
        header: this.headers(false),
        expectDataType: http.HttpDataType.STRING,
        connectTimeout: 8000,
        readTimeout: 15000
      });
      const text: string = typeof res.result === 'string' ? res.result as string : '';
      if (res.responseCode !== 200) {
        throw new AnnotationError(`ANNOTATION_HTTP_${res.responseCode}`,
          httpMessage(res.responseCode, extractErrorText(text)));
      }
      let root: Record<string, Object>;
      try {
        root = JSON.parse(text) as Record<string, Object>;
      } catch (e) {
        throw new AnnotationError('ANNOTATION_BAD_JSON', '标注服务返回的不是 JSON');
      }
      const okVal: Object = root['ok'];
      if (typeof okVal === 'boolean' && !(okVal as boolean)) {
        const m: string = getString(root, ['message', 'error']);
        throw new AnnotationError('ANNOTATION_REJECTED', m.length > 0 ? m : '标注服务返回失败');
      }
      let arrObj: Object = root['annotations'];
      if (!Array.isArray(arrObj)) {
        arrObj = root['data'];
      }
      if (!Array.isArray(arrObj)) {
        return [];
      }
      const out: SceneAnnotation[] = [];
      const arr: Object[] = arrObj as Object[];
      for (const item of arr) {
        const a: SceneAnnotation | null = this.normalizeOne(item, cid);
        if (a !== null) {
          out.push(a);
        }
      }
      return out;
    } catch (e) {
      throw this.networkError(e);
    } finally {
      req.destroy();
    }
  }

  /** 写入一条真实标注；返回服务端回显的 annotation（可能缺失） */
  async create(draft: SceneAnnotationDraft): Promise<SceneAnnotation | null> {
    const base: string = this.requireBase();
    const cid: string = draft.case_id.trim();
    if (cid.length === 0) {
      throw new AnnotationError('ANNOTATION_NO_CASE', '请先填写关联案件编号');
    }
    const label: string = draft.label.trim();
    if (label.length === 0) {
      throw new AnnotationError('ANNOTATION_NO_LABEL', '请填写标注标签');
    }
    const draftUid: string = draft.uid !== undefined ? draft.uid.trim() : '';
    const uid: string = draftUid.length > 0
      ? draftUid
      : `ann_${Date.now()}_${Math.floor(Math.random() * 100000)}`;
    const body: AnnotationPayload = {
      case_id: cid,
      kind: normalizeAnnotationKind(draft.kind),
      label: label,
      x: clamp01(draft.x),
      y: clamp01(draft.y),
      z: clamp01(draft.z),
      note: draft.note.trim(),
      uid: uid,
      client_id: uid
    };
    const evidenceId: string = draft.evidence_id.trim();
    if (evidenceId.length > 0) {
      body.evidence_id = evidenceId;
    }
    const req: http.HttpRequest = http.createHttp();
    try {
      const res: http.HttpResponse = await req.request(`${base}/scene/annotation`, {
        method: http.RequestMethod.POST,
        header: this.headers(true),
        extraData: JSON.stringify(body),
        expectDataType: http.HttpDataType.STRING,
        connectTimeout: 8000,
        readTimeout: 15000
      });
      const text: string = typeof res.result === 'string' ? res.result as string : '';
      if (res.responseCode !== 200 && res.responseCode !== 201) {
        throw new AnnotationError(`ANNOTATION_HTTP_${res.responseCode}`,
          httpMessage(res.responseCode, extractErrorText(text)));
      }
      if (text.length === 0) {
        return null;
      }
      let root: Record<string, Object>;
      try {
        root = JSON.parse(text) as Record<string, Object>;
      } catch (e) {
        throw new AnnotationError('ANNOTATION_BAD_JSON', '标注服务返回的不是 JSON');
      }
      const okVal: Object = root['ok'];
      if (typeof okVal === 'boolean' && !(okVal as boolean)) {
        const m: string = getString(root, ['message', 'error']);
        throw new AnnotationError('ANNOTATION_REJECTED', m.length > 0 ? m : 'Agent 未接受该标注');
      }
      const echo: Object = root['annotation'];
      if (typeof echo === 'object' && echo !== null) {
        return this.normalizeOne(echo, cid);
      }
      return null;
    } catch (e) {
      throw this.networkError(e);
    } finally {
      req.destroy();
    }
  }

  /** 尝试读取案件证据列表（GET /case/overview）；结构未知时宽容解析，失败返回空 */
  async fetchEvidenceOptions(caseId: string): Promise<EvidenceOption[]> {
    const base: string = this.requireBase();
    const cid: string = caseId.trim();
    if (cid.length === 0) {
      return [];
    }
    const url: string = `${base}/case/overview?case_id=${encodeURIComponent(cid)}`;
    const req: http.HttpRequest = http.createHttp();
    try {
      const res: http.HttpResponse = await req.request(url, {
        method: http.RequestMethod.GET,
        header: this.headers(false),
        expectDataType: http.HttpDataType.STRING,
        connectTimeout: 8000,
        readTimeout: 12000
      });
      if (res.responseCode !== 200) {
        return [];
      }
      const text: string = typeof res.result === 'string' ? res.result as string : '';
      if (text.length === 0) {
        return [];
      }
      let root: Record<string, Object>;
      try {
        root = JSON.parse(text) as Record<string, Object>;
      } catch (e) {
        return [];
      }
      const candidates: Object[] = [];
      const keys: string[] = ['evidences', 'evidence', 'items', 'list'];
      for (const key of keys) {
        const v: Object = root[key];
        if (Array.isArray(v)) {
          candidates.push(v);
        }
      }
      const data: Object = root['data'];
      if (typeof data === 'object' && data !== null) {
        const d: Record<string, Object> = data as Record<string, Object>;
        for (const key of keys) {
          const v: Object = d[key];
          if (Array.isArray(v)) {
            candidates.push(v);
          }
        }
      }
      if (candidates.length === 0) {
        return [];
      }
      const out: EvidenceOption[] = [];
      const seen: Set<string> = new Set<string>();
      for (const cand of candidates) {
        const arr: Object[] = cand as Object[];
        for (const item of arr) {
          if (typeof item !== 'object' || item === null) {
            continue;
          }
          const o: Record<string, Object> = item as Record<string, Object>;
          const id: string = getString(o, ['evidence_id', 'evidenceId', 'id', 'evidence_no']);
          if (id.length === 0 || seen.has(id)) {
            continue;
          }
          seen.add(id);
          const label: string = getString(o, ['label', 'title', 'name', 'summary', 'file_name']);
          out.push({ id: id, label: label.length > 0 ? label : `证据 ${id}` });
          if (out.length >= 50) {
            return out;
          }
        }
      }
      return out;
    } catch (e) {
      return [];
    } finally {
      req.destroy();
    }
  }
}

export const agentAnnotationService: AgentAnnotationService = new AgentAnnotationService();

/** 3D 标注小球句柄：记录创建出的节点与资源，便于刷新/关闭时释放 */
export class Annotation3DMarkers {
  nodes: Geometry[] = [];
  resources: SceneResource[] = [];
  count: number = 0;
  failed: number = 0;
  lastError: string = '';

  dispose(): void {
    for (const node of this.nodes) {
      try {
        node.destroy();
      } catch (e) {
        // 已释放时忽略
      }
    }
    this.nodes = [];
    for (const r of this.resources) {
      try {
        r.destroy();
      } catch (e) {
        // 已释放时忽略
      }
    }
    this.resources = [];
    this.count = 0;
  }
}

function hexToVec4(hex: string): Vec4 {
  let h: string = hex.trim();
  if (h.startsWith('#')) {
    h = h.substring(1);
  }
  if (h.length === 3) {
    h = `${h.charAt(0)}${h.charAt(0)}${h.charAt(1)}${h.charAt(1)}${h.charAt(2)}${h.charAt(2)}`;
  }
  const r: number = parseInt(h.substring(0, 2), 16) / 255;
  const g: number = parseInt(h.substring(2, 4), 16) / 255;
  const b: number = parseInt(h.substring(4, 6), 16) / 255;
  return { x: isNaN(r) ? 0.5 : r, y: isNaN(g) ? 0.5 : g, z: isNaN(b) ? 0.5 : b, w: 1 };
}

const MARKER_SPAN_X: number = 2.4;
const MARKER_SPAN_Y: number = 1.2;
const MARKER_SPAN_Z: number = 2.4;
const MARKER_RADIUS: number = 0.07;
const MAX_3D_MARKERS: number = 64;

/**
 * 在 ArkGraphics3D 场景中为标注放置小球节点（真实 3D 图元）。
 * 位置换算：x/y 为归一化平面坐标，z 为归一化高度提示；这里映射到一个以相机前方为中心的近似立方区域，
 * 属于 UI 近似摆放，不代表真实世界坐标。失败由调用方保留 2D 叠加。
 */
export async function addAnnotationMarkers(scene: Scene,
  annotations: SceneAnnotation[]): Promise<Annotation3DMarkers> {
  const handle: Annotation3DMarkers = new Annotation3DMarkers();
  const root = scene.root;
  if (root === null) {
    handle.lastError = '场景没有根节点';
    return handle;
  }
  const factory = scene.getResourceFactory();
  const meshByKind: Map<string, MeshResource> = new Map<string, MeshResource>();
  const matByKind: Map<string, Material> = new Map<string, Material>();
  const total: number = Math.min(annotations.length, MAX_3D_MARKERS);
  for (let i = 0; i < total; i++) {
    const a: SceneAnnotation = annotations[i];
    const kind: string = normalizeAnnotationKind(a.kind);
    try {
      const existingMesh: MeshResource | undefined = meshByKind.get(kind);
      let mesh: MeshResource;
      if (existingMesh !== undefined) {
        mesh = existingMesh;
      } else {
        const sphere: SphereGeometry = new SphereGeometry();
        sphere.radius = MARKER_RADIUS;
        sphere.segmentCount = 10;
        mesh = await factory.createMesh({ name: `scene-anno-mesh-${kind}` }, sphere);
        meshByKind.set(kind, mesh);
        handle.resources.push(mesh);
      }
      const existingMat: Material | undefined = matByKind.get(kind);
      let mat: Material;
      if (existingMat !== undefined) {
        mat = existingMat;
      } else {
        const unlit: UnlitMaterial =
          await factory.createMaterial({ name: `scene-anno-mat-${kind}` }, MaterialType.UNLIT) as UnlitMaterial;
        unlit.cullMode = CullMode.NONE;
        unlit.baseColor.factor = hexToVec4(annotationKindColor(kind));
        mat = unlit;
        matByKind.set(kind, mat);
        handle.resources.push(mat);
      }
      const node: Geometry = await factory.createGeometry({ name: `scene-anno-${i}` }, mesh);
      node.mesh.materialOverride = mat;
      const nx: number = (clamp01(a.x) - 0.5) * MARKER_SPAN_X;
      const ny: number = (clamp01(a.z) - 0.5) * MARKER_SPAN_Y + 0.1;
      const nz: number = (clamp01(a.y) - 0.5) * MARKER_SPAN_Z;
      node.position = { x: nx, y: ny, z: nz };
      node.visible = true;
      root.children.append(node);
      handle.nodes.push(node);
      handle.count++;
    } catch (e) {
      handle.failed++;
      handle.lastError = annotationErrorMessage(e);
    }
  }
  return handle;
}
