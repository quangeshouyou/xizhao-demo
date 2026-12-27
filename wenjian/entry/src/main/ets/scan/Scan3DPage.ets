// 端侧 3DGS 现场扫描：SpatialReconKit + AR Engine 本地重建，不依赖云服务。
// 扫描完成后用 SpatialReconKit GSPlugin 加载 PLY，支持单指旋转/双指缩放，并可点选添加现场标注。
import { common, abilityAccessCtrl, Permissions, PermissionRequestResult } from '@kit.AbilityKit';
import { promptAction, window, router } from '@kit.ArkUI';
import { fileIo as fs } from '@kit.CoreFileKit';
import { http } from '@kit.NetworkKit';
import { util } from '@kit.ArkTS';
import { BusinessError } from '@kit.BasicServicesKit';
import { Theme } from '../theme/Theme';
import { CameraPreviewCanvas } from './CameraPreviewCanvas';
import { ModelViewer } from './ModelViewer';
import { agentRepo } from '../agent/AgentRepository';
import { syncQueue, SyncTask } from '../data/SyncQueue';
import {
  ScanHeartbeatController,
  ScanHeartbeatProgress,
  ScanHeartbeatResult,
  ScanJoinResult,
  ScanSessionRecord,
  ScanSessionStatus,
  ScanUploadProgress,
  scanErrorText,
  scanSessionClient,
  scanSessionStore
} from './ScanSessionClient';
import { ScanFragmentUploadResult, scanFragmentUploader } from './ScanFragmentUploader';
import { CaptureCenter } from './CaptureCenter';
import { PageHeader } from '../components/PageHeader';
import { CasePicker } from '../components/CasePicker';
import { presenceReporter } from '../common/PresenceReporter';
import { stepReporter, refs1 } from '../common/StepReporter';
import { captureService } from './CaptureService';
import { captureSettings } from '../common/CaptureSettings';
import scanModule from 'libscan3d.so';

interface HitPoint { hit: boolean; distance: number; x: number; y: number; z: number; }
interface HitModule { hitTest: (px: number, py: number) => HitPoint; }
interface MeasurePoint { x: number; y: number; z: number; distance: number; }
interface PlaceBody { id: string; x: number; y: number; z: number; status: string; uid: string; client_id: string; }
interface PlyElementInfo { name: string; count: number; propNames: string[]; propTypes: string[]; }

interface StatsModule {
  getStats: () => CameraFrame;
}

interface CameraPreviewModule {
  getCameraFrame: () => CameraFrame;
}

interface FilterModule {
  filterPly: (inPath: string, outPath: string, opacityThreshold: number, maxScale: number) => boolean;
}

interface CameraFrame {
  width: number;
  height: number;
  tracking: number;
  featureCount: number;
  frameCount: number;
  maxReached: boolean;
  reconStatus: number;
  rgb?: Uint8Array;
  points?: Float32Array;
}

interface SceneModelMeta {
  model_path: string; real_length: number; real_width: number; real_height: number;
  scale_x: number; scale_y: number; scale_z: number;
  rotation_x: number; rotation_y: number; rotation_z: number;
  offset_x: number; offset_y: number; offset_z: number;
  environment: string; weather: string; incident_time: string; lighting: string;
}

interface SceneModelBody {
  case_id: string; kind: string; label: string;
  x: number; y: number; z: number; note: string; metadata: SceneModelMeta;
  uid: string; client_id: string;
}

interface ScanAnnoBody {
  case_id: string; kind: string; label: string;
  x: number; y: number; z: number; note: string;
  evidence_id?: string;
  uid: string; client_id: string;
}

interface ScanAnnotation {
  id: string;
  kind: string;
  label: string;
  x: number;
  y: number;
  z: number;
  note: string;
  metadata?: Record<string, Object>;
}

/** 后端案件列表条目（GET /cases） */
interface CaseOption {
  id: string;
  caseNo: string;
  title: string;
  status: string;
}

/** 单独扫描保存的证物/痕迹/尸体/细节条目，可关联到现场 3D */
interface SceneItem {
  id: string;
  kind: string;
  label: string;
  modelPath: string;
  note: string;
  at: number;
}

type ScanPhase = 'idle' | 'scanning' | 'building' | 'done';

/** 本地保存的扫描记录：退出页面或重启应用后仍可重新查看历史扫描 PLY */
interface ScanRecord {
  id: string;
  room: string;
  modelPath: string;
  caseId: string;
  caseLabel: string;
  at: number;
}

/** 扫描现场质控目标：达到该帧数且跟踪稳定即提示可结束扫描 */
const SCAN_QUALITY_TARGET_FRAMES: number = 120;
const SCAN_QUALITY_MIN_FEATURES: number = 100;

interface LocalSceneCache {
  annotations: ScanAnnotation[];
  params?: Record<string, Object>;
}

@Component
struct ScanHud {
  @Prop autoMeasure: boolean = true;
  @Prop phase: string = 'idle';
  onMaxReached: () => void = (): void => {};
  onSizeTick: () => void = (): void => {};
  @State private frames: number = 0;
  @State private tracking: number = 2;
  @State private features: number = 0;
  @State private live: string = '';
  @State private durationSec: number = 0;
  @State private coverage: number = 0;
  @State private qualityText: string = '';
  @State private qualityColor: string = '#FFFFFF';
  @State private brightnessText: string = '';
  @State private brightnessWarn: string = '';
  @State private brightnessColor: string = '#FFFFFF';
  private timer: number = -1;
  private sizeAt: number = 0;
  private scanStartedAt: number = 0;
  private okStreak: number = 0;
  private lastBrightnessAt: number = 0;

  aboutToAppear(): void {
    if (this.timer !== -1) { clearInterval(this.timer); }
    this.scanStartedAt = 0;
    this.okStreak = 0;
    this.lastBrightnessAt = 0;
    this.timer = setInterval((): void => { this.tick(); }, captureSettings.profile().scan_tick_ms);
  }
  aboutToDisappear(): void {
    if (this.timer !== -1) { clearInterval(this.timer); this.timer = -1; }
  }
  private tick(): void {
    if (this.phase !== 'scanning') { return; }
    try {
      const statMod = scanModule as StatsModule;
      const f: CameraFrame = statMod.getStats();
      if (this.scanStartedAt === 0) { this.scanStartedAt = Date.now(); }
      if (this.frames !== f.frameCount) { this.frames = f.frameCount; }
      if (this.tracking !== f.tracking) { this.tracking = f.tracking; }
      if (this.features !== f.featureCount) { this.features = f.featureCount; }
      if (f.maxReached) { this.onMaxReached(); }
      if (this.autoMeasure && f.width > 0 && f.height > 0) {
        const hitMod = scanModule as HitModule;
        const r: HitPoint = hitMod.hitTest(f.width / 2, f.height / 2);
        const txt: string = r.hit ? `AR 自动测距 ${r.distance.toFixed(2)} 米` : (this.live.length === 0 ? 'AR 自动测距同步中…' : this.live);
        if (this.live !== txt) { this.live = txt; }
      }
      const now: number = Date.now();
      const dur: number = Math.max(0, Math.floor((now - this.scanStartedAt) / 1000));
      if (this.durationSec !== dur) { this.durationSec = dur; }
      // 跟踪连续性计数（tracking===0 为正常跟踪）
      if (f.tracking === 0) {
        if (this.okStreak < 100000) { this.okStreak++; }
      } else {
        this.okStreak = 0;
      }
      const cov: number = Math.min(100, Math.round((this.frames / SCAN_QUALITY_TARGET_FRAMES) * 100));
      if (this.coverage !== cov) { this.coverage = cov; }
      let qtext: string = '';
      let qcolor: string = '#FFFFFF';
      if (f.frameCount === 0) {
        qtext = '正在初始化相机跟踪…';
        qcolor = '#FFFFFF';
      } else if (f.tracking !== 0) {
        if (f.tracking === 1) {
          qtext = '跟踪暂停：请缓慢移动手机回到纹理丰富区域';
          qcolor = '#fbbf24';
        } else {
          qtext = '跟踪丢失：请缓慢平稳移动，避免对准白墙/地面';
          qcolor = '#f87171';
        }
      } else if (f.featureCount >= 0 && f.featureCount < SCAN_QUALITY_MIN_FEATURES) {
        qtext = '特征点过少：移动太快或缺纹理，请慢速平移';
        qcolor = '#fbbf24';
      } else if (this.frames >= SCAN_QUALITY_TARGET_FRAMES && this.okStreak >= 6) {
        qtext = '覆盖度良好，可结束扫描';
        qcolor = '#34d399';
      } else if (this.frames >= SCAN_QUALITY_TARGET_FRAMES) {
        qtext = '帧数已足够，保持平稳跟踪确认覆盖…';
        qcolor = '#34d399';
      } else {
        qtext = `覆盖度 ${cov}%：请缓慢绕现场移动采集更多视角`;
        qcolor = '#FFFFFF';
      }
      if (this.qualityText !== qtext) { this.qualityText = qtext; }
      if (this.qualityColor !== qcolor) { this.qualityColor = qcolor; }
      // 光照/亮度：约每秒抽样一帧真实 RGB 像素计算平均亮度，避免高频遍历卡顿
      if (now - this.lastBrightnessAt >= captureSettings.profile().brightness_sample_ms) {
        this.lastBrightnessAt = now;
        this.measureBrightness();
      }
      if (now - this.sizeAt > 10000) { this.sizeAt = now; this.onSizeTick(); }
    } catch (e) { /* 单帧异常忽略 */ }
  }
  private measureBrightness(): void {
    try {
      const mod = scanModule as CameraPreviewModule;
      const frame: CameraFrame = mod.getCameraFrame();
      const rgb: Uint8Array | undefined = frame.rgb;
      if (rgb === undefined || rgb.length < 4) { return; }
      // 原生 rgb 为降采样 RGBA（4 字节/像素），按步长抽样至多约 600 像素
      const pixels: number = Math.floor(rgb.length / 4);
      if (pixels <= 0) { return; }
      const step: number = Math.max(1, Math.floor(pixels / 600));
      let sum: number = 0;
      let count: number = 0;
      for (let i: number = 0; i < pixels; i += step) {
        const o: number = i * 4;
        if (o + 2 >= rgb.length) { break; }
        const r: number = rgb[o];
        const g: number = rgb[o + 1];
        const b: number = rgb[o + 2];
        sum += 0.299 * r + 0.587 * g + 0.114 * b;
        count++;
      }
      if (count === 0) { return; }
      const avg: number = sum / count;
      let warn: string = '';
      let color: string = '#FFFFFF';
      const text: string = `亮度 ${Math.round(avg)}`;
      if (avg < 45) {
        warn = '环境过暗：建议开启补光/闪光灯';
        color = '#fbbf24';
      } else if (avg > 215) {
        warn = '画面过曝：避免强光直射镜头';
        color = '#fbbf24';
      }
      if (this.brightnessText !== text) { this.brightnessText = text; }
      if (this.brightnessWarn !== warn) { this.brightnessWarn = warn; }
      if (this.brightnessColor !== color) { this.brightnessColor = color; }
    } catch (e) { /* 亮度计算失败忽略 */ }
  }
  build() {
    Column({ space: 3 }) {
      Text(this.live.length > 0 ? this.live : 'AR 自动测距同步中…')
        .fontSize(12).fontColor('#FFFFFF').fontWeight(FontWeight.Medium)
      Row({ space: 6 }) {
        Progress({ value: this.coverage, total: 100, type: ProgressType.Linear })
          .width(90)
          .color(this.coverage >= 100 ? '#34d399' : '#60a5fa')
        Text(`${this.coverage}%`).fontSize(9).fontColor('#FFFFFF')
      }.alignItems(VerticalAlign.Center)
      Text(`已采集 ${this.frames} 帧 · 特征点 ${this.features} · ${this.durationSec}s`)
        .fontSize(10).fontColor('rgba(255,255,255,0.85)')
      if (this.qualityText.length > 0) {
        Text(this.qualityText).fontSize(9).fontColor(this.qualityColor)
      }
      if (this.brightnessText.length > 0) {
        Text(this.brightnessWarn.length > 0 ? `${this.brightnessText} · ${this.brightnessWarn}` : this.brightnessText)
          .fontSize(9).fontColor(this.brightnessColor)
      }
    }
    .padding({ left: 10, right: 10, top: 6, bottom: 6 })
    .backgroundColor('rgba(0,0,0,0.38)').borderRadius(9)
    .alignItems(HorizontalAlign.Center)
    .position({ x: 10, y: 10 })
  }
}

@Component
export struct Scan3DPage {
  @Prop caseId: string = '';
  // 扫描 tab 升级为现场采集中心：默认采集中心首页，可进入原 3DGS 扫描完整页面
  @State private showCaptureCenter: boolean = true;
  @State private supported: boolean = false;
  @State private phase: ScanPhase = 'idle';
  @State private frames: number = 0;
  @State private progress: number = 0;
  @State private modelPath: string = '';
  @State private tracking: number = 2;
  @State private features: number = 0;
  @State private notice: string = '';
  @State private error: string = '';
  @State private showViewer: boolean = false;
  @State private roomName: string = '现场';
  @State private syncing: boolean = false;
  @State private syncNote: string = '';
  @State private agentBase: string = 'http://192.168.200.18:8766';
  @State private queueCount: number = 0;
  @State private queueFailedCount: number = 0;
  @State private queueAuthError: boolean = false;
  @State private queueFailedTasks: SyncTask[] = [];
  @State private queueSessionInvalid: number = 0;
  private queueListener: () => void = (): void => {};
  private localParams: Record<string, Object> | null = null;

  private currentToken(): string {
    return agentRepo.getConfig().token.trim();
  }

  /** 统一从 AgentRepository 读取地址与令牌，避免各页配置分裂 */
  private jsonHeaders(): Record<string, string> {
    const h: Record<string, string> = { 'Content-Type': 'application/json' };
    const token: string = this.currentToken();
    if (token.length > 0) { h['X-Sync-Token'] = token; }
    return h;
  }
  private authHeaders(): Record<string, string> {
    const h: Record<string, string> = {};
    const token: string = this.currentToken();
    if (token.length > 0) { h['X-Sync-Token'] = token; }
    return h;
  }
  private binHeaders(): Record<string, string> {
    const h: Record<string, string> = { 'Content-Type': 'application/octet-stream' };
    const token: string = this.currentToken();
    if (token.length > 0) { h['X-Sync-Token'] = token; }
    return h;
  }
  private ingestBase(): string {
    const i: number = this.agentBase.lastIndexOf(':');
    if (i > 0) { return this.agentBase.substring(0, i) + ':8767'; }
    return 'http://192.168.200.18:8767';
  }
  @State private annotations: ScanAnnotation[] = [];
  @State private annotateMode: boolean = false;
  @State private selectedAnnoId: string = '';
  @State private items: SceneItem[] = [];
  @State private scanHistory: ScanRecord[] = [];
  @State private itemKind: string = '证物';
  @State private linkingItemId: string = '';
  @State private viewItemPath: string = '';
  @State private viewItemLabel: string = '';
  @State private annoKind: string = 'evidence';
  @State private annoLabel: string = '';
  @State private annoNote: string = '';
  @State private annoX: number = 0.5;
  @State private annoY: number = 0.5;
  @State private previewW: number = 1;
  @State private previewH: number = 1;
  @State private realLength: string = '';
  @State private realWidth: string = '';
  @State private realHeight: string = '';
  @State private envText: string = '';
  @State private weatherText: string = '';
  @State private incidentTime: string = '';
  @State private lightingText: string = '日光';
  @State private transformJson: string = '{}';
  @State private modelNote: string = '';
  @State private caseInput: string = '';
  @State private connText: string = '';
  @State private measureMode: boolean = false;
  @State private measurePoints: MeasurePoint[] = [];
  @State private measureText: string = '';
  // 案件自动识别与选择（不再要求手输案件编号）
  @State private cases: CaseOption[] = [];
  @State private casesLoading: boolean = false;
  @State private casesNote: string = '';
  @State private pickedCaseId: string = '';
  @State private pickedCaseTitle: string = '';
  @State private manualCase: boolean = false;
  // 扫描时 AR 自动测距（准星连续测距）与自动实测尺寸
  @State private autoMeasure: boolean = true;
  @State private liveDistance: string = '';
  @State private autoSizeNote: string = '';
  @State private placingId: string = '';
  @State private placingLabel: string = '';
  @State private framePixW: number = 0;
  @State private framePixH: number = 0;
  @State private unitW: number = 1;
  @State private unitH: number = 1;
  // 多设备协同扫描：加入会话 / 心跳 / 片段上传 / 状态
  @State private coopJoinCode: string = '';
  @State private coopDeviceName: string = '鸿蒙勘查手机';
  @State private coopJoining: boolean = false;
  @State private coopJoined: boolean = false;
  @State private coopSessionId: string = '';
  @State private coopDeviceId: string = '';
  @State private coopSliceLabel: string = '';
  @State private coopParticipants: number = 0;
  @State private coopMergeStatus: string = '';
  @State private coopNotices: string[] = [];
  @State private coopHbText: string = '';
  @State private coopNote: string = '';
  @State private coopError: string = '';
  @State private coopFrameCount: number = 0;
  @State private coopPhase: string = 'idle';
  @State private coopStatusRefreshing: boolean = false;
  @State private coopStatusText: string = '';
  @State private coopFragments: string[] = [];
  @State private coopUploading: boolean = false;
  @State private coopUploadDone: number = 0;
  @State private coopUploadTotal: number = 0;
  @State private coopUploadPercent: number = 0;
  @State private coopUploadText: string = '';
  @State private coopUploadResult: string = '';
  private coopToken: string = '';
  private coopChunkSize: number = 512 * 1024;
  private coopMaxFragmentMb: number = 0;
  private coopHeartbeat: ScanHeartbeatController = new ScanHeartbeatController();

  private workPath: string = '';
  private timer: number = -1;
  private starting: boolean = false;
  private baseModelPath: string = '';
  private arSamples: number[] = [];   // 扫描中命中的 AR 世界坐标样本（米）
  private lastSizeAt: number = 0;
  private autoSavedSize: boolean = false;
  private disposed: boolean = false;

  private track(step: string, status: string, detail?: Record<string, Object>,
    refs?: Record<string, string>): void {
    try {
      const r: Record<string, string> = refs !== undefined ? refs : {};
      const cid: string = this.effectiveCaseId();
      if (cid.length > 0 && r['caseId'] === undefined) {
        r['caseId'] = cid;
      }
      stepReporter.step('scan3d', step, cid, this.pickedCaseTitle, status, detail, r);
    } catch (e) {
      // 忽略
    }
  }

  aboutToAppear(): void {
    this.disposed = false;
    this.track('page_opened', 'ok');
    if (this.showCaptureCenter && presenceReporter.getPage() === 'scan') {
      presenceReporter.setActivity('capturing');
    }
    this.setKeepScreenOn(true);
    this.loadItems();
    this.loadScanHistory();
    this.restoreCoopSession();
    // 订阅离线同步队列条目数，页面底部显示“待同步 N 条，联网自动重传”
    try {
      this.queueListener = (): void => { void this.refreshQueueCount(); };
      syncQueue.addListener(this.queueListener);
      void this.refreshQueueCount();
    } catch (e) { /* ignore */ }
    let ctx: common.UIAbilityContext | null = null;
    try { ctx = getContext(this) as common.UIAbilityContext; } catch (e) { ctx = null; }
    const boot = async (): Promise<void> => {
      if (ctx !== null) {
        try { await agentRepo.ensureInit(ctx); } catch (e) {
          console.error(`[Scan3D] agent config: ${JSON.stringify(e)}`);
        }
      }
      if (this.disposed) { return; }
      // 恢复上次采集选择的案件（若父页未指定且尚未选择）
      try {
        if (ctx !== null) {
          await captureService.ensureInit(ctx);
          if (this.caseId.length === 0 && this.pickedCaseId.length === 0) {
            const saved = captureService.getSelectedCase();
            if (saved.id.length > 0) {
              this.pickedCaseId = saved.id;
              this.pickedCaseTitle = saved.title;
            }
          }
        }
      } catch (e) { /* ignore */ }
      const cfg = agentRepo.getConfig();
      if (cfg.baseUrl.trim().length > 0) {
        let b: string = cfg.baseUrl.trim();
        while (b.endsWith('/')) { b = b.substring(0, b.length - 1); }
        this.agentBase = b;
      }
      try { this.supported = scanModule.isSupport(); } catch (e) { this.supported = false; }
      if (this.caseId.length > 0) {
        this.pickedCaseId = this.caseId;
        this.loadAnnotations(); this.loadModelParams();
      }
      if (this.effectiveCaseId().length > 0) { this.loadItemsFromBackend(); }
      this.loadCases();
    };
    void boot();
  }

  private async refreshQueueCount(): Promise<void> {
    try {
      const arr = await syncQueue.list();
      const failed: SyncTask[] = arr.filter((t: SyncTask): boolean =>
        t.status === 'failed_manual' || t.status === 'session_invalid');
      const auth: boolean = syncQueue.hasAuthError();
      let invalidCount: number = 0;
      for (const t of failed) {
        if (t.status === 'session_invalid') {
          invalidCount++;
        }
      }
      if (!this.disposed) {
        if (this.queueCount !== arr.length) { this.queueCount = arr.length; }
        if (this.queueFailedCount !== failed.length) { this.queueFailedCount = failed.length; }
        if (this.queueAuthError !== auth) { this.queueAuthError = auth; }
        if (this.queueSessionInvalid !== invalidCount) { this.queueSessionInvalid = invalidCount; }
        this.queueFailedTasks = failed;
      }
    } catch (e) { /* ignore */ }
  }

  /** 清除本机协同会话（会话失效后重新加入前使用） */
  private clearCoopSession(): void {
    try { this.coopHeartbeat.stop(); } catch (e) { /* ignore */ }
    if (this.coopSessionId.length > 0) {
      try { scanSessionStore.removeSession(this.coopSessionId); } catch (e) { /* ignore */ }
    }
    this.coopJoined = false;
    this.coopSessionId = '';
    this.coopToken = '';
    this.coopDeviceId = '';
    this.coopSliceLabel = '';
    this.coopParticipants = 0;
    this.coopMergeStatus = '';
    this.coopNotices = [];
    this.coopHbText = '';
    this.coopStatusText = '';
    this.coopFragments = [];
    this.coopNote = '已清除本机协同会话；重新输入加入码即可重新加入（失效的旧片段任务请在队列中删除后重新上传）';
    this.coopError = '';
    if (presenceReporter.getPage() === 'scan') {
      presenceReporter.setActivity(this.showCaptureCenter ? 'capturing' : 'idle');
    }
  }

  private async retryQueueTask(id: string): Promise<void> {
    await syncQueue.retry(id);
    await this.refreshQueueCount();
  }

  private async removeQueueTask(id: string): Promise<void> {
    await syncQueue.remove(id);
    await this.refreshQueueCount();
  }

  /** 当前生效案件：父页传入 > 自动识别/手动选择 > 手动输入兜底 */
  private effectiveCaseId(): string {
    if (this.caseId.length > 0) return this.caseId;
    if (this.pickedCaseId.length > 0) return this.pickedCaseId;
    return this.caseInput.trim();
  }

  /** 采集中心选择案件后同步到 3D 扫描页面状态 */
  private pickCaseFromCapture(id: string): void {
    for (const c of this.cases) {
      if (c.id === id) {
        this.onCasePicked(c);
        return;
      }
    }
    if (this.cases.length > 0 && id === this.cases[0].id) {
      this.onCasePicked(this.cases[0]);
    }
  }

  /** 从犀照后端自动识别全部案件并列出，供现场直接选择 */
  private async loadCases(): Promise<void> {
    if (this.casesLoading) return;
    this.casesLoading = true;
    this.casesNote = '正在自动识别案件…';
    const req = http.createHttp();
    try {
      const res = await req.request(`${this.agentBase}/cases?limit=50`, {
        method: http.RequestMethod.GET, header: this.authHeaders(),
        expectDataType: http.HttpDataType.STRING,
        connectTimeout: 5000, readTimeout: 8000
      });
      if (res.responseCode !== 200) {
        this.casesNote = res.responseCode === 401
          ? '案件识别鉴权失败 HTTP 401：请在「设置 → 同步与令牌（犀照）」核对桌面同步令牌'
          : `案件识别失败 HTTP ${res.responseCode}（请确认已连接犀照后端）`;
        return;
      }
      const obj = JSON.parse(String(res.result)) as Record<string, Object>;
      const raw = obj['cases'];
      const list: CaseOption[] = [];
      if (Array.isArray(raw)) {
        for (const it of raw as Object[]) {
          const o = it as Record<string, Object>;
          const id: string = String(o['id'] ?? o['case_id'] ?? '');
          if (id.length === 0) { continue; }
          list.push({
            id: id,
            caseNo: String(o['case_no'] ?? ''),
            title: String(o['title'] ?? ''),
            status: String(o['status'] ?? '')
          });
        }
      }
      this.cases = list;
      if (list.length === 0) {
        this.casesNote = '后端暂无案件，可手动输入编号';
        this.manualCase = true;
        return;
      }
      // 自动选中：父页案件 > 已选案件 > 唯一案件
      const prefer: string = this.caseId.length > 0 ? this.caseId : this.pickedCaseId;
      const hit = list.find((c: CaseOption): boolean => c.id === prefer);
      if (hit !== undefined) {
        this.pickedCaseId = hit.id;
        this.pickedCaseTitle = `${hit.caseNo} ${hit.title}`.trim();
      } else if (this.caseId.length === 0 && list.length === 1) {
        this.pickedCaseId = list[0].id;
        this.pickedCaseTitle = `${list[0].caseNo} ${list[0].title}`.trim();
      }
      this.casesNote = this.caseId.length > 0
        ? `已自动关联当前案件，共识别 ${list.length} 个案件`
        : `已自动识别 ${list.length} 个案件，点选即可关联`;
    } catch (e) {
      this.casesNote = '案件识别失败：请确认手机与犀照桌面端在同一网络';
      promptAction.showToast({ message: '案件列表加载失败，可手动输入案件编号或检查网络' });
    } finally {
      req.destroy();
      this.casesLoading = false;
    }
  }

  /** 下拉选项：编号 + 标题 */
  private caseOptions(): SelectOption[] {
    const out: SelectOption[] = [];
    for (const c of this.cases) {
      const no: string = c.caseNo.length > 0 ? c.caseNo + ' · ' : '';
      out.push({ value: `${no}${c.title.length > 0 ? c.title : c.id}` });
    }
    return out;
  }

  private caseSelectedIndex(): number {
    if (this.cases.length === 0) return 0;
    const id: string = this.effectiveCaseId();
    for (let i = 0; i < this.cases.length; i++) {
      if (this.cases[i].id === id) return i;
    }
    return 0;
  }

  private caseSelectedLabel(): string {
    if (this.pickedCaseId.length === 0 && this.effectiveCaseId().length === 0) return '请选择案件';
    const idx: number = this.caseSelectedIndex();
    if (this.cases.length > 0 && this.cases[idx].id === this.effectiveCaseId()) {
      const no: string = this.cases[idx].caseNo.length > 0 ? this.cases[idx].caseNo + ' · ' : '';
      return `${no}${this.cases[idx].title.length > 0 ? this.cases[idx].title : this.cases[idx].id}`;
    }
    return this.caseId.length > 0 ? this.caseId : '请选择案件';
  }

  /** 选择案件后立即切换到该案件的数据（标注/证物/模型参数） */
  private onCasePicked(c: CaseOption): void {
    if (c.id === this.pickedCaseId) return;
    this.pickedCaseId = c.id;
    this.pickedCaseTitle = `${c.caseNo} ${c.title}`.trim();
    presenceReporter.setCase(c.id, this.pickedCaseTitle);
    this.casesNote = `已选择案件：${this.pickedCaseTitle}`;
    try {
      captureService.setSelectedCase(c.id, this.pickedCaseTitle);
    } catch (e) { /* 尚未初始化时忽略 */ }
    this.annotations = [];
    this.items = [];
    this.loadAnnotations();
    this.loadModelParams();
    this.loadItemsFromBackend();
  }

  /** 把接口对象转成可持久化的 Record（ArkTS 严格模式下的安全拷贝） */
  private toRecord(obj: Object): Record<string, Object> {
    try {
      return JSON.parse(JSON.stringify(obj)) as Record<string, Object>;
    } catch (e) {
      return {};
    }
  }

  // ===== 本地离线缓存（filesDir/scene_cache_<case>.json）：离线也能查看模型标注与参数 =====

  private sceneCacheFile(caseId: string): string {
    const ctx = getContext(this) as common.UIAbilityContext;
    let safe: string = '';
    for (let i: number = 0; i < caseId.length; i++) {
      const ch: string = caseId.charAt(i);
      const ok: boolean = (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'z') ||
        (ch >= 'A' && ch <= 'Z') || ch === '_' || ch === '-' || ch === '.';
      safe += ok ? ch : '_';
    }
    if (safe.length === 0) { safe = 'unknown'; }
    return `${ctx.filesDir}/scene_cache_${safe}.json`;
  }

  private readSceneCache(caseId: string): LocalSceneCache | null {
    try {
      const p: string = this.sceneCacheFile(caseId);
      let exists: boolean = true;
      try { fs.statSync(p); } catch (e) { exists = false; }
      if (!exists) { return null; }
      const f = fs.openSync(p, fs.OpenMode.READ_ONLY);
      let text: string = '';
      try {
        const stat = fs.statSync(f.fd);
        const ab: ArrayBuffer = new ArrayBuffer(stat.size);
        fs.readSync(f.fd, ab);
        text = util.TextDecoder.create('utf-8').decodeToString(new Uint8Array(ab));
      } finally { fs.closeSync(f); }
      if (text.trim().length === 0) { return null; }
      const obj: Record<string, Object> = JSON.parse(text) as Record<string, Object>;
      const cache: LocalSceneCache = { annotations: [] };
      const arr: Object = obj['annotations'];
      if (Array.isArray(arr)) {
        cache.annotations = arr as ScanAnnotation[];
      }
      const params: Object = obj['params'];
      if (typeof params === 'object' && params !== null && !Array.isArray(params)) {
        cache.params = params as Record<string, Object>;
      }
      return cache;
    } catch (e) {
      return null;
    }
  }

  private writeSceneCache(caseId: string, cache: LocalSceneCache): void {
    try {
      const p: string = this.sceneCacheFile(caseId);
      const enc: util.TextEncoder = new util.TextEncoder();
      const bytes: Uint8Array = enc.encodeInto(JSON.stringify(cache));
      const ab: ArrayBuffer = new ArrayBuffer(bytes.length);
      new Uint8Array(ab).set(bytes);
      const tmp: string = p + '.tmp';
      const f = fs.openSync(tmp, fs.OpenMode.CREATE | fs.OpenMode.WRITE_ONLY | fs.OpenMode.TRUNC);
      try { fs.writeSync(f.fd, ab); } finally { fs.closeSync(f); }
      try {
        fs.renameSync(tmp, p);
      } catch (re) {
        try { if (fs.statSync(p)) { fs.unlinkSync(p); } } catch (ue) { /* 可能不存在 */ }
        fs.renameSync(tmp, p);
      }
    } catch (e) { /* 本地缓存失败不阻塞业务 */ }
  }

  private persistSceneCache(): void {
    const cid: string = this.effectiveCaseId();
    if (cid.length === 0) { return; }
    const cache: LocalSceneCache = { annotations: this.annotations };
    if (this.localParams !== null) {
      cache.params = this.localParams;
    }
    this.writeSceneCache(cid, cache);
  }

  private annoSignature(a: ScanAnnotation): string {
    return `${a.kind}|${a.label}|${a.x.toFixed(3)}|${a.y.toFixed(3)}|${a.z.toFixed(3)}|${a.note}`;
  }

  private async enqueueSceneAnnotation(endpoint: string, body: Record<string, Object>, label: string): Promise<void> {
    try {
      await syncQueue.enqueue('scene_annotation', { 'endpoint': endpoint, 'body': body });
      if (!this.disposed) {
        this.syncNote = `${label}已离线保存，联网自动重传`;
      }
      await this.refreshQueueCount();
    } catch (e) {
      if (!this.disposed) {
        this.syncNote = `${label}离线队列写入失败：${JSON.stringify(e)}`;
      }
    }
  }

  private async enqueueModelSync(caseId: string, modelName: string, reason: string): Promise<void> {
    try {
      const payload: Record<string, Object> = {
        '__action': 'model_sync',
        'case_id': caseId,
        'name': modelName,
        'model_path': this.modelPath,
        'real_length': Number(this.realLength || '0'),
        'real_width': Number(this.realWidth || '0'),
        'real_height': Number(this.realHeight || '0')
      };
      await syncQueue.enqueue('scene_annotation', payload);
      if (!this.disposed) {
        this.syncNote = `${reason}：本地模型已保留，已加入离线队列，联网自动重传`;
      }
      await this.refreshQueueCount();
    } catch (e) {
      if (!this.disposed) {
        this.syncNote = `${reason}：离线队列写入失败：${JSON.stringify(e)}`;
      }
    }
  }

  /** 证物条目同步到犀照（持久、跨端共用）；网络失败时写入离线队列 */
  private syncItemToBackend(id: string, kind: string, label: string, model: string, note: string): void {
    // 幂等键：证物用稳定 item id，重试时 uid/client_id 保持不变
    const payload: Record<string, Object> = {
      'case_id': this.effectiveCaseId(), 'id': id, 'uid': id, 'client_id': id,
      'kind': kind, 'label': label, 'model_path': model, 'note': note
    };
    void this.postEvidenceItem(payload);
  }

  private async postEvidenceItem(payload: Record<string, Object>): Promise<void> {
    const id: string = (payload['id'] as string) ?? '';
    const label: string = (payload['label'] as string) ?? '';
    const req = http.createHttp();
    try {
      const res = await req.request(`${this.agentBase}/evidence/item`, {
        method: http.RequestMethod.POST,
        header: this.jsonHeaders(),
        extraData: JSON.stringify(payload),
        expectDataType: http.HttpDataType.STRING,
        connectTimeout: 5000,
        readTimeout: 10000
      });
      const text: string = res.result === undefined || res.result === null ? '' : String(res.result);
      let ok: boolean = res.responseCode === 200 || res.responseCode === 201;
      if (ok && text.trim().startsWith('{')) {
        try {
          const o: Record<string, Object> = JSON.parse(text) as Record<string, Object>;
          if (o['ok'] === false) { ok = false; }
        } catch (pe) { /* 非 JSON 按 HTTP 状态处理 */ }
      }
      if (ok) {
        await syncQueue.removeByField('evidence_item', 'id', id);
        if (!this.disposed) { this.syncNote = `证物「${label}」已同步到犀照`; }
      } else {
        await this.enqueueEvidence(payload, `证物同步失败 HTTP ${res.responseCode}`);
      }
    } catch (e) {
      await this.enqueueEvidence(payload, '网络不可用');
    } finally {
      req.destroy();
    }
  }

  private async enqueueEvidence(payload: Record<string, Object>, reason: string): Promise<void> {
    const label: string = (payload['label'] as string) ?? '';
    try {
      await syncQueue.enqueue('evidence_item', payload);
      if (!this.disposed) {
        this.syncNote = `证物「${label}」已本地保存（${reason}），联网自动重传`;
      }
      await this.refreshQueueCount();
    } catch (e) {
      if (!this.disposed) {
        this.syncNote = `证物「${label}」离线队列写入失败：${JSON.stringify(e)}`;
      }
    }
  }

  /** 从犀照拉取证物条目，合并进本地列表 */
  private loadItemsFromBackend(): void {
    try {
      const req = http.createHttp();
      const reqCase: string = this.effectiveCaseId();
      req.request(`${this.agentBase}/evidence/items?case_id=${encodeURIComponent(reqCase)}`, {
        method: http.RequestMethod.GET, header: this.authHeaders(),
        expectDataType: http.HttpDataType.STRING,
        connectTimeout: 5000, readTimeout: 10000
      }).then((r: http.HttpResponse): void => {
        req.destroy();
        // 请求期间案件已切换：丢弃过期结果
        if (this.effectiveCaseId() !== reqCase) { return; }
        try {
          const obj = JSON.parse(r.result as string) as Record<string, Object>;
          const arr = (obj['items'] as Object[]) ?? [];
          const merged: SceneItem[] = this.items.slice();
          for (const it of arr) {
            const o = it as Record<string, Object>;
            const id: string = (o['id'] as string) ?? '';
            if (id.length === 0) { continue; }
            if (merged.some((x: SceneItem): boolean => x.id === id)) { continue; }
            merged.push({
              id: id,
              kind: (o['kind'] as string) ?? '证物',
              label: (o['label'] as string) ?? '',
              modelPath: (o['model_path'] as string) ?? '',
              note: (o['note'] as string) ?? '',
              at: Date.now()
            });
          }
          this.items = merged;
        } catch (e) { /* ignore parse */ }
      }).catch((e: Error): void => { req.destroy(); });
    } catch (e) { /* ignore */ }
  }

  private itemsDir(): string {
    const ctx = getContext(this) as common.UIAbilityContext;
    return `${ctx.filesDir}/items`;
  }
  private itemsFile(): string {
    const ctx = getContext(this) as common.UIAbilityContext;
    return `${ctx.filesDir}/scene_items.json`;
  }
  private loadItems(): void {
    try {
      const p: string = this.itemsFile();
      let exists: boolean = true;
      try { fs.statSync(p); } catch (e) { exists = false; }
      if (!exists) { this.items = []; return; }
      const f = fs.openSync(p, fs.OpenMode.READ_ONLY);
      const stat = fs.statSync(f.fd);
      const ab: ArrayBuffer = new ArrayBuffer(stat.size);
      fs.readSync(f.fd, ab);
      fs.closeSync(f);
      const text: string = util.TextDecoder.create('utf-8').decodeToString(new Uint8Array(ab));
      const arr = JSON.parse(text) as SceneItem[];
      this.items = Array.isArray(arr) ? arr : [];
    } catch (e) { this.items = []; }
  }
  private persistItems(): void {
    try {
      const p: string = this.itemsFile();
      const enc: util.TextEncoder = new util.TextEncoder();
      const bytes: Uint8Array = enc.encodeInto(JSON.stringify(this.items));
      const ab: ArrayBuffer = new ArrayBuffer(bytes.length);
      new Uint8Array(ab).set(bytes);
      const f = fs.openSync(p, fs.OpenMode.CREATE | fs.OpenMode.WRITE_ONLY | fs.OpenMode.TRUNC);
      fs.writeSync(f.fd, ab);
      fs.closeSync(f);
    } catch (e) { this.syncNote = '证物库保存失败：' + JSON.stringify(e); }
  }
  /* ===== 历史扫描记录（filesDir/scan_history.json，退出/重启后可重新查看） ===== */
  private scanHistoryFile(): string {
    const ctx = getContext(this) as common.UIAbilityContext;
    return `${ctx.filesDir}/scan_history.json`;
  }
  private loadScanHistory(): void {
    this.scanHistory = [];
    try {
      const p: string = this.scanHistoryFile();
      let exists: boolean = true;
      try { fs.statSync(p); } catch (e) { exists = false; }
      if (exists) {
        const f = fs.openSync(p, fs.OpenMode.READ_ONLY);
        const stat = fs.statSync(f.fd);
        const ab: ArrayBuffer = new ArrayBuffer(stat.size);
        fs.readSync(f.fd, ab);
        fs.closeSync(f);
        const text: string = util.TextDecoder.create('utf-8').decodeToString(new Uint8Array(ab));
        const arr = JSON.parse(text) as ScanRecord[];
        const list: ScanRecord[] = Array.isArray(arr) ? arr : [];
        const alive: ScanRecord[] = [];
        for (const r of list) {
          try { fs.accessSync(r.modelPath); alive.push(r); } catch (e) { /* 文件已删 */ }
        }
        this.scanHistory = alive;
      }
    } catch (e) { this.scanHistory = []; console.error('[Scan3D] history read err ' + JSON.stringify(e)); }
    // 兼容升级前已扫描但未写入历史的 result.ply（filesDir/scan_<时间戳>/）
    try {
      const ctx = getContext(this) as common.UIAbilityContext;
      const root: string = ctx.filesDir;
      const names: string[] = fs.listFileSync(root);
      let added: number = 0;
      for (const nm of names) {
        if (!nm.startsWith('scan_')) { continue; }
        const dir: string = `${root}/${nm}`;
        const cands: string[] = [`${dir}/result_filtered.ply`, `${dir}/result.ply`];
        let pick: string = '';
        for (const c of cands) {
          try { fs.accessSync(c); pick = c; break; } catch (e) { /* 尝试下一个 */ }
        }
        if (pick.length === 0) { continue; }
        let ts: number = Date.now();
        const suffix: string = nm.substring(5);
        const parsed: number = parseInt(suffix, 10);
        if (!isNaN(parsed) && parsed > 1000000000000) { ts = parsed; }
        let dup: boolean = false;
        for (const r of this.scanHistory) {
          if (r.modelPath === pick) { dup = true; break; }
        }
        if (!dup) {
          const rec: ScanRecord = { id: `scan_${ts}_${nm}`, room: '历史扫描', modelPath: pick, caseId: '', caseLabel: '', at: ts };
          this.scanHistory.push(rec);
          added++;
        }
      }
      this.scanHistory.sort((a: ScanRecord, b: ScanRecord): number => b.at - a.at);
      if (this.scanHistory.length > 30) { this.scanHistory = this.scanHistory.slice(0, 30); }
      if (added > 0 || this.scanHistory.length > 0) { this.persistScanHistory(); }
      console.info(`[Scan3D] history total=${this.scanHistory.length} added=${added}`);
    } catch (e) { console.error('[Scan3D] history migrate err ' + JSON.stringify(e)); }
  }
  private persistScanHistory(): void {
    try {
      const enc: util.TextEncoder = new util.TextEncoder();
      const bytes: Uint8Array = enc.encodeInto(JSON.stringify(this.scanHistory));
      const ab: ArrayBuffer = new ArrayBuffer(bytes.length);
      new Uint8Array(ab).set(bytes);
      const f = fs.openSync(this.scanHistoryFile(), fs.OpenMode.CREATE | fs.OpenMode.WRITE_ONLY | fs.OpenMode.TRUNC);
      fs.writeSync(f.fd, ab);
      fs.closeSync(f);
    } catch (e) { /* 历史保存失败不影响扫描 */ }
  }
  private fmtScanTime(at: number): string {
    const d = new Date(at);
    const p = (n: number): string => n < 10 ? '0' + n.toString() : n.toString();
    return `${d.getFullYear()}-${p(d.getMonth() + 1)}-${p(d.getDate())} ${p(d.getHours())}:${p(d.getMinutes())}`;
  }
  private rememberCurrentScan(): void {
    if (this.modelPath.length === 0) { return; }
    const room: string = this.roomName.trim().length > 0 ? this.roomName.trim() : '现场';
    const rec: ScanRecord = {
      id: `scan_${Date.now()}`,
      room: room,
      modelPath: this.modelPath,
      caseId: this.effectiveCaseId(),
      caseLabel: this.caseSelectedLabel(),
      at: Date.now()
    };
    const rest: ScanRecord[] = this.scanHistory.filter((r: ScanRecord): boolean => r.modelPath !== rec.modelPath);
    this.scanHistory = [rec].concat(rest).slice(0, 30);
    this.persistScanHistory();
  }
  private openScanRecord(rec: ScanRecord): void {
    try { fs.accessSync(rec.modelPath); } catch (e) {
      this.syncNote = '该历史扫描文件已不存在，已从列表移除';
      this.scanHistory = this.scanHistory.filter((r: ScanRecord): boolean => r.id !== rec.id);
      this.persistScanHistory();
      return;
    }
    this.modelPath = rec.modelPath;
    this.baseModelPath = rec.modelPath;
    this.roomName = rec.room;
    this.phase = 'done';
    this.showViewer = true;
    this.notice = `已打开历史扫描：${rec.room}（${this.fmtScanTime(rec.at)}）`;
    if (rec.caseId.length > 0) { this.pickedCaseId = rec.caseId; }
    try { this.loadModelParams(); } catch (e) { /* ignore */ }
    try { this.loadAnnotations(); } catch (e) { /* ignore */ }
  }
  private removeScanRecord(id: string): void {
    this.scanHistory = this.scanHistory.filter((r: ScanRecord): boolean => r.id !== id);
    this.persistScanHistory();
  }

  /** 把当前扫描重建的 PLY 存为一条证物条目（证物/尸体/痕迹/细节） */
  private saveAsItem(): void {
    if (this.modelPath.length === 0) { this.syncNote = '请先完成扫描重建'; return; }
    const label: string = this.annoLabel.trim().length > 0 ? this.annoLabel.trim() : `${this.itemKind}${this.items.length + 1}`;
    const id: string = `item_${Date.now()}`;
    const dir: string = this.itemsDir();
    try { fs.mkdirSync(dir, true); } catch (e) { /* 可能已存在 */ }
    const dest: string = `${dir}/${id}.ply`;
    try {
      const src = fs.openSync(this.modelPath, fs.OpenMode.READ_ONLY);
      try { fs.copyFileSync(src.fd, dest); } finally { fs.closeSync(src); }
    } catch (e) { this.syncNote = '证物模型保存失败：' + JSON.stringify(e); return; }
    this.items = this.items.concat([{ id: id, kind: this.itemKind, label: label, modelPath: dest, note: this.annoNote.trim(), at: Date.now() }]);
    this.persistItems();
    if (this.effectiveCaseId().length > 0) { this.syncItemToBackend(id, this.itemKind, label, dest, this.annoNote.trim()); }
    this.syncNote = `已存为证物条目：${label}`;
    promptAction.showToast({ message: `已保存证物：${label}` });
  }
  /** 选中一条证物，进入"点 3D 视图落点"的关联流程 */
  private linkItem(id: string): void {
    const it: SceneItem | undefined = this.items.find((x: SceneItem): boolean => x.id === id);
    if (it === undefined) return;
    this.linkingItemId = id;
    this.annoKind = it.kind;
    this.annoLabel = it.label;
    this.annoNote = it.note;
    this.annotateMode = true;
    // 证物条目中文类别映射到桌面标注白名单英文枚举
    this.annoKind = this.mapKind(it.kind);
    this.syncNote = `关联证物「${it.label}」：到 3D 视图点位置落点`;
  }
  /** 中文证物类别 -> 桌面 /scene/annotation 白名单 kind */
  private mapKind(k: string): string {
    if (k === '证物' || k === 'evidence') return 'evidence';
    if (k === '尸体') return 'body';
    if (k === '痕迹') return 'trace';
    if (k === '凶器工具' || k === '工具') return 'tool';
    if (k === '电子设备') return 'phone';
    if (k === '摄像头') return 'camera';
    if (k === '出入口') return 'other';
    if (k === '重点部位') return 'other';
    if (k.length > 0 && k.charCodeAt(0) < 128) return k;
    return 'evidence';
  }
  private viewItem(it: SceneItem): void {
    this.viewItemPath = it.modelPath;
    this.viewItemLabel = it.label;
  }

  aboutToDisappear(): void {
    this.setKeepScreenOn(false);
    this.disposed = true;
    try { this.coopHeartbeat.stop(); } catch (e) { /* ignore */ }
    try {
      if (this.coopJoined && this.coopSessionId.length > 0) {
        scanSessionStore.updateHeartbeat(this.coopSessionId, this.coopParticipants, this.coopMergeStatus, this.coopNotices);
      }
    } catch (e) { /* ignore */ }
    try { syncQueue.removeListener(this.queueListener); } catch (e) { /* ignore */ }
    if (this.phase === 'building') {
      // 端侧重建进行中直接 release 可能导致 Native 崩溃/产物损坏：保持轮询，完成后释放
      this.notice = '端侧重建仍在进行，完成后自动释放资源';
      if (this.timer === -1) {
        this.timer = setInterval((): void => { this.poll(); }, 500);
      }
      return;
    }
    if (this.timer !== -1) { clearInterval(this.timer); this.timer = -1; }
    if (this.phase === 'scanning') {
      try { scanModule.stopScan(); } catch (e) {}
    }
    try { scanModule.release(); } catch (e) {}
  }

  private async setKeepScreenOn(on: boolean): Promise<void> {
    try {
      const win = await window.getLastWindow(getContext(this));
      await win.setWindowKeepScreenOn(on);
    } catch (e) {}
  }

  private async requestCamera(ctx: common.UIAbilityContext): Promise<boolean> {
    try {
      const at = abilityAccessCtrl.createAtManager();
      const ps: Array<Permissions> = ['ohos.permission.CAMERA', 'ohos.permission.ACCELEROMETER', 'ohos.permission.GYROSCOPE'];
      const r: PermissionRequestResult = await at.requestPermissionsFromUser(ctx, ps);
      return r.authResults[0] === 0;
    } catch (e) { return false; }
  }

  private async startScan(): Promise<void> {
    if (this.starting || this.phase === 'scanning' || this.phase === 'building') return;
    this.starting = true;
    this.setKeepScreenOn(true);
    this.error = '';
    try {
      if (!this.supported) { promptAction.showToast({ message: '当前设备不支持端侧 3D 重建' }); return; }
      const ctx = getContext(this) as common.UIAbilityContext;
      if (!(await this.requestCamera(ctx))) { promptAction.showToast({ message: '需要相机权限' }); return; }
      this.workPath = `${ctx.filesDir}/scan_${Date.now()}`;
      fs.mkdirSync(this.workPath);
      if (!scanModule.startScan(this.workPath)) {
        this.error = '启动扫描失败，请确认相机权限和设备支持';
        return;
      }
      this.phase = 'scanning'; this.frames = 0; this.progress = 0; this.modelPath = ''; this.notice = '';
      presenceReporter.setActivity('scanning_3d');
      this.track('started', 'ok');
      // AR 会话已在 startScan 内自动开启；扫描全程与 3DGS 推帧同步自动测距（无需手动点选）
      this.measureMode = false;
      this.autoMeasure = true;
      this.arSamples = [];
      this.lastSizeAt = 0;
      this.autoSizeNote = '';
      this.autoSavedSize = false;
      this.measurePoints = [];
      this.measureText = '';
      this.liveDistance = '';
      if (this.timer !== -1) { clearInterval(this.timer); this.timer = -1; }
      // 扫描期由 ScanHud 子组件独立轮询，父页不再整体重绘
    } catch (e) {
      const err = e as BusinessError;
      this.error = `启动扫描失败：${err.message}`;
      this.track('started', 'failed');
    } finally { this.starting = false; }
  }

  private poll(): void {
    if (this.phase === 'building') {
      try {
        const p: number = scanModule.getProgress();
        if (!this.disposed) {
          this.progress = p;
        }
      } catch (e) {}
      if (!scanModule.isScanning()) {
        if (this.disposed) {
          // 页面已离开：重建完成后安全释放 Native 资源，不再改写组件状态
          if (this.timer !== -1) { clearInterval(this.timer); this.timer = -1; }
          try { scanModule.release(); } catch (e) {}
          return;
        }
        this.phase = 'done';
        presenceReporter.setActivity(this.coopJoined ? 'cooperate_scan' : 'idle');
        if (this.timer !== -1) { clearInterval(this.timer); this.timer = -1; }
        try { this.modelPath = scanModule.getModelPath(); this.baseModelPath = this.modelPath; } catch (e) {}
        try { scanModule.release(); } catch (e) {}
        if (this.modelPath.length > 0) {
          this.notice = '端侧 3DGS 重建完成，已生成本地 PLY（保留完整重建结果）';
          this.rememberCurrentScan();
          promptAction.showToast({ message: '3D 重建完成' });
          const db: Record<string, Object> = {};
          db['frames'] = this.frames;
          this.track('build_finished', 'ok', db);
          if (this.effectiveCaseId().length > 0) { this.syncModel(); }
          // 重建完成后先等待加载已有模型参数，再决定是否自动保存，避免覆盖已有参数
          this.afterBuild();
        } else {
          this.error = '重建失败：未生成模型文件';
          this.track('build_finished', 'failed');
        }
      }
    }
  }

  /** 重建完成后的参数收尾：先 await 加载已有参数；无已有参数才用 AR 实测值自动保存 */
  private async afterBuild(): Promise<void> {
    let existing: boolean = false;
    if (this.effectiveCaseId().length > 0) {
      try {
        existing = await this.loadModelParams();
      } catch (e) {
        existing = false;
      }
    }
    if (this.disposed) {
      return;
    }
    this.loadAnnotations();
    if (!existing && !this.autoSavedSize && this.effectiveCaseId().length > 0 && Number(this.realLength) > 0.3) {
      this.autoSavedSize = true;
      await this.saveModelParams();
    }
  }

  /**
   * 全自动测算现场真实物理尺寸：
   * 优先使用 AR 引擎世界点云（米制），不够时回退到扫描中命中的世界坐标样本。
   * 结果自动填入真实尺寸，并在重建完成后自动写入 3DGS 模型参数（无需手动点选）。
   */
  private estimateArSize(): void {
    try {
      const xs: number[] = [];
      const ys: number[] = [];
      const zs: number[] = [];
      let arr: Float32Array | null = null;
      try { arr = scanModule.getPointCloud(); } catch (e) { arr = null; }
      if (arr !== null && arr.length >= 90) {
        const count: number = Math.floor(arr.length / 3);
        const stepPts: number = Math.max(1, Math.floor(count / 6000));
        for (let i = 0; i < count; i += stepPts) {
          xs.push(arr[i * 3]); ys.push(arr[i * 3 + 1]); zs.push(arr[i * 3 + 2]);
        }
      }
      const sc: number = Math.floor(this.arSamples.length / 3);
      for (let i = 0; i < sc; i++) {
        xs.push(this.arSamples[i * 3]); ys.push(this.arSamples[i * 3 + 1]); zs.push(this.arSamples[i * 3 + 2]);
      }
      if (xs.length < 8) return;
      xs.sort((a: number, b: number): number => a - b);
      ys.sort((a: number, b: number): number => a - b);
      zs.sort((a: number, b: number): number => a - b);
      const qt = (v: number[], p: number): number => {
        const k: number = Math.round(p * (v.length - 1));
        return v[Math.min(v.length - 1, Math.max(0, k))];
      };
      // 2%–98% 分位，抑制离群点
      const ex: number = qt(xs, 0.98) - qt(xs, 0.02);
      const ey: number = qt(ys, 0.98) - qt(ys, 0.02);
      const ez: number = qt(zs, 0.98) - qt(zs, 0.02);
      const L: number = Math.max(ex, ez);
      const W: number = Math.min(ex, ez);
      const H: number = ey;
      if (!(L > 0.3) || !(H > 0.2)) return;
      this.realLength = L.toFixed(2);
      this.realWidth = W.toFixed(2);
      this.realHeight = H.toFixed(2);
      this.autoSizeNote = `AR 自动测算实际尺寸：${L.toFixed(2)}×${W.toFixed(2)}×${H.toFixed(2)} 米（将自动写入 3DGS 模型参数）`;
    } catch (e) { /* 自动测算失败不打断扫描 */ }
  }

  private measureAt(nx: number, ny: number): void {
    if (this.framePixW <= 0 || this.framePixH <= 0) {
      try {
        const f: CameraFrame = (scanModule as StatsModule).getStats();
        if (f.width > 0 && f.height > 0) {
          this.framePixW = f.width;
          this.framePixH = f.height;
        }
      } catch (e) {}
    }
    if (this.framePixW <= 0 || this.framePixH <= 0) {
      this.measureText = '未获取到相机帧尺寸，请稍候再点选测距';
      return;
    }
    try {
      const mod = scanModule as HitModule;
      const r: HitPoint = mod.hitTest(nx * this.framePixW, ny * this.framePixH);
      if (!r.hit) { this.measureText = '未命中平面，请对准地面/墙面/物体再点'; return; }
      const pts = this.measurePoints.slice();
      pts.push({ x: r.x, y: r.y, z: r.z, distance: r.distance });
      while (pts.length > 2) pts.shift();
      this.measurePoints = pts;
      if (pts.length === 2) {
        const dx = pts[0].x - pts[1].x, dy = pts[0].y - pts[1].y, dz = pts[0].z - pts[1].z;
        const d = Math.sqrt(dx * dx + dy * dy + dz * dz);
        this.measureText = `实测距离 ${d.toFixed(3)} 米（AR 世界坐标）`;
      } else {
        this.measureText = `已取第 1 点，距相机 ${r.distance.toFixed(2)} 米；再点第二点`;
      }
    } catch (e) {
      this.measureText = '测距失败：' + JSON.stringify(e);
    }
  }

  private stopScan(): void {
    if (this.phase !== 'scanning') return;
    try {
      const f: CameraFrame = (scanModule as StatsModule).getStats();
      if (f.width > 0 && f.height > 0) {
        this.framePixW = f.width;
        this.framePixH = f.height;
      }
    } catch (e) {}
    this.estimateArSize();
    this.phase = 'building'; this.progress = 0;
    try { scanModule.stopScan(); } catch (e) {}
    if (this.timer !== -1) { clearInterval(this.timer); }
    this.timer = setInterval((): void => { this.poll(); }, 500);
    this.notice = '已停止采集，正在端侧重建 3DGS…';
    const ds: Record<string, Object> = {};
    ds['frames'] = this.frames;
    this.track('scan_stopped', 'ok', ds);
  }

  /** 扫描期的 AR 世界点采样（由 ScanHud 周期触发） */
  private sampleArCenter(): void {
    try {
      const statMod = scanModule as StatsModule;
      const f: CameraFrame = statMod.getStats();
      if (f.width <= 0 || f.height <= 0) { return; }
      if (this.framePixW !== f.width) { this.framePixW = f.width; }
      if (this.framePixH !== f.height) { this.framePixH = f.height; }
      const hitMod = scanModule as HitModule;
      const r: HitPoint = hitMod.hitTest(f.width / 2, f.height / 2);
      if (r.hit && this.arSamples.length < 3000) {
        this.arSamples.push(r.x, r.y, r.z);
      }
      this.estimateArSize();
    } catch (e) {}
  }

  private denoisePly(strength: number = 0.03): void {
    const src = this.baseModelPath.length > 0 ? this.baseModelPath : this.modelPath;
    if (src.length === 0) return;
    try {
      const out = src.substring(0, src.length - 4) + '_filtered.ply';
      const mod = scanModule as FilterModule;
      const ok: boolean = mod.filterPly(src, out, strength, 1.5);
      if (ok) {
        const wasOpen = this.showViewer;
        this.showViewer = false;
        this.modelPath = out;
        // 更新历史记录中当前扫描为去絮后的文件，避免退出后查看回未去絮版本
        this.scanHistory = this.scanHistory.map((r: ScanRecord): ScanRecord => {
          if (r.modelPath === src) {
            return { id: r.id, room: r.room, modelPath: out, caseId: r.caseId, caseLabel: r.caseLabel, at: r.at };
          }
          return r;
        });
        this.persistScanHistory();
        this.notice = strength < 0.08 ? '保细节去絮完成（低置信度/离群高斯），正在重载视图' : '强力去絮完成（可能损失部分细节），正在重载视图';
        if (wasOpen) {
          setTimeout((): void => { this.showViewer = true; }, 80);
        }
      } else {
        this.notice = '去絮状物未执行或失败，保留原始 PLY';
      }
    } catch (e) {
      this.notice = '去絮状物异常，保留原始 PLY';
    }
  }

  // ===== 多设备协同扫描 =====

  private recordText(rec: Record<string, Object> | null, key: string): string {
    if (rec === null) {
      return '';
    }
    const v: Object | undefined = rec[key];
    if (typeof v === 'string') {
      return v as string;
    }
    if (typeof v === 'number') {
      return `${v as number}`;
    }
    return '';
  }

  private restoreCoopSession(): void {
    try {
      const rec: ScanSessionRecord | null = scanSessionStore.getActive();
      if (rec === null || rec.session_id.length === 0 || rec.device_token.length === 0) {
        return;
      }
      this.coopJoined = true;
      this.coopSessionId = rec.session_id;
      this.coopDeviceId = rec.device_id;
      this.coopToken = rec.device_token;
      this.coopSliceLabel = rec.slice_label;
      if (rec.join_code.length > 0) {
        this.coopJoinCode = rec.join_code;
      }
      if (rec.device_name.length > 0) {
        this.coopDeviceName = rec.device_name;
      }
      this.coopParticipants = rec.participants;
      this.coopMergeStatus = rec.merge_status;
      this.coopNotices = rec.notices.slice();
      this.coopChunkSize = rec.chunk_size > 0 ? rec.chunk_size : 512 * 1024;
      this.coopMaxFragmentMb = rec.max_fragment_mb;
      this.coopNote = '已恢复上次协同会话状态（页面重进自动续心跳）';
      this.startCoopHeartbeat();
    } catch (e) { /* 恢复失败不阻塞页面 */ }
  }

  private buildHeartbeatProgress(): ScanHeartbeatProgress {
    let frames: number = this.frames;
    let tracking: number = this.tracking;
    let features: number = this.features;
    if (this.phase === 'scanning' || this.phase === 'building') {
      try {
        const f: CameraFrame = (scanModule as StatsModule).getStats();
        if (f.frameCount > 0) {
          frames = f.frameCount;
        }
        tracking = f.tracking;
        features = f.featureCount;
      } catch (e) { /* 扫描未运行时忽略 */ }
    }
    if (!this.disposed) {
      if (this.coopFrameCount !== frames) {
        this.coopFrameCount = frames;
      }
      if (this.coopPhase !== this.phase) {
        this.coopPhase = this.phase;
      }
    }
    const qc: Record<string, Object> = {
      'tracking': tracking,
      'features': features,
      'scan_frames': frames,
      'scan_phase': this.phase
    };
    return { frames: frames, phase: this.phase, qc: qc };
  }

  private startCoopHeartbeat(): void {
    if (this.coopSessionId.length === 0 || this.coopToken.length === 0) {
      return;
    }
    this.coopHeartbeat.start(
      this.coopSessionId,
      this.coopToken,
      (): ScanHeartbeatProgress => this.buildHeartbeatProgress(),
      (r: ScanHeartbeatResult): void => { this.onCoopHeartbeat(r); },
      (msg: string): void => {
        if (!this.disposed) {
          this.coopHbText = `心跳异常：${msg}`;
        }
      }
    );
  }

  private onCoopHeartbeat(r: ScanHeartbeatResult): void {
    if (this.disposed) {
      return;
    }
    this.coopParticipants = r.participants;
    this.coopMergeStatus = r.merge_status;
    this.coopNotices = r.notices.slice();
    this.coopHbText = `心跳正常 · 参与方 ${r.participants} · 合并 ${r.merge_status.length > 0 ? r.merge_status : '未知'}`;
    try {
      scanSessionStore.updateHeartbeat(this.coopSessionId, r.participants, r.merge_status, r.notices);
    } catch (e) { /* 持久化失败不阻塞心跳 */ }
  }

  private async joinCoop(): Promise<void> {
    if (this.coopJoining) {
      return;
    }
    const code: string = this.coopJoinCode.trim();
    if (code.length === 0) {
      this.coopError = '请输入协同会话加入码';
      return;
    }
    const devName: string = this.coopDeviceName.trim().length > 0 ? this.coopDeviceName.trim() : '鸿蒙勘查手机';
    this.coopJoining = true;
    this.coopError = '';
    this.coopNote = '正在加入协同会话…';
    try {
      const res: ScanJoinResult = await scanSessionClient.join(code, devName);
      const rec: ScanSessionRecord = {
        session_id: res.session_id,
        device_id: res.device_id,
        device_token: res.device_token,
        slice_label: res.slice_label,
        join_code: code,
        device_name: devName,
        session_rev: res.session_rev,
        chunk_size: res.upload.chunk_size,
        max_fragment_mb: res.upload.max_fragment_mb,
        joined_at: Date.now(),
        participants: 1,
        merge_status: '',
        notices: [],
        uploaded_fragment_ids: [],
        fragment_ids: {}
      };
      scanSessionStore.upsert(rec);
      this.coopToken = res.device_token;
      this.coopSessionId = res.session_id;
      this.coopDeviceId = res.device_id;
      this.coopSliceLabel = res.slice_label;
      this.coopChunkSize = res.upload.chunk_size;
      this.coopMaxFragmentMb = res.upload.max_fragment_mb;
      this.coopParticipants = 1;
      this.coopMergeStatus = '';
      this.coopNotices = [];
      this.coopHbText = '';
      this.coopStatusText = '';
      this.coopFragments = [];
      this.coopJoined = true;
      this.coopNote = `已加入协同会话：${res.session_id}（分片 ${res.slice_label.length > 0 ? res.slice_label : '-'}）`;
      this.coopError = '';
      const dj: Record<string, Object> = {};
      dj['slice'] = res.slice_label;
      this.track('coop_joined', 'ok', dj, refs1('taskId', res.session_id));
      presenceReporter.setActivity('cooperate_scan');
      presenceReporter.setDetailCoop(1, 0, res.slice_label);
      this.startCoopHeartbeat();
      promptAction.showToast({ message: '已加入协同扫描会话' });
      void syncQueue.flush();
    } catch (e) {
      this.coopError = `加入失败：${scanErrorText(e as Object)}`;
      this.coopNote = '';
      this.track('coop_joined', 'failed');
    } finally {
      this.coopJoining = false;
    }
  }

  private async refreshCoopStatus(): Promise<void> {
    if (this.coopStatusRefreshing || this.coopSessionId.length === 0) {
      return;
    }
    this.coopStatusRefreshing = true;
    this.coopError = '';
    try {
      const st: ScanSessionStatus = await scanSessionClient.status(this.coopSessionId, this.coopToken);
      this.coopParticipants = st.participantsCount;
      this.coopMergeStatus = st.merge_status;
      const sl: string = this.recordText(st.session, 'slice_label');
      if (sl.length > 0) {
        this.coopSliceLabel = sl;
      }
      const lines: string[] = [];
      for (const f of st.fragments) {
        const label: string = f.name.length > 0 ? f.name : (f.fragment_id.length > 0 ? f.fragment_id : '片段');
        const dev: string = f.device_name.length > 0 ? ` · ${f.device_name}` : '';
        const sizeTxt: string = f.bytes > 0 ? ` · ${(f.bytes / 1024).toFixed(1)}KB` : '';
        lines.push(`${label} · ${f.status.length > 0 ? f.status : '未知'}${sizeTxt}${dev}`);
      }
      this.coopFragments = lines;
      let resultTxt: string = '';
      if (st.result !== null) {
        const rp: string = this.recordText(st.result, 'ply_path');
        const rp2: string = this.recordText(st.result, 'path');
        const rp3: string = this.recordText(st.result, 'result_path');
        const rp4: string = this.recordText(st.result, 'output_path');
        const chosen: string = rp.length > 0 ? rp : (rp2.length > 0 ? rp2 : (rp3.length > 0 ? rp3 : rp4));
        if (chosen.length > 0) {
          resultTxt = ` · 融合结果 ${chosen}`;
        }
      }
      this.coopStatusText = `片段 ${st.fragments.length} 个 · 合并状态 ${st.merge_status.length > 0 ? st.merge_status : '未知'}${resultTxt}`;
      try {
        scanSessionStore.updateHeartbeat(this.coopSessionId, st.participantsCount, st.merge_status, this.coopNotices);
      } catch (pe) { /* ignore persist */ }
      this.coopNote = '协同状态已刷新';
    } catch (e) {
      this.coopError = `刷新协同状态失败：${scanErrorText(e as Object)}`;
    } finally {
      this.coopStatusRefreshing = false;
    }
  }

  private async uploadCoopFragment(): Promise<void> {
    if (this.coopUploading) {
      return;
    }
    if (!this.coopJoined || this.coopSessionId.length === 0) {
      this.coopError = '请先加入协同会话';
      return;
    }
    if (this.modelPath.length === 0) {
      this.coopError = '请先完成扫描重建生成 PLY';
      return;
    }
    let rec: ScanSessionRecord | null = scanSessionStore.getById(this.coopSessionId);
    if (rec === null) {
      rec = {
        session_id: this.coopSessionId,
        device_id: this.coopDeviceId,
        device_token: this.coopToken,
        slice_label: this.coopSliceLabel,
        join_code: this.coopJoinCode.trim(),
        device_name: this.coopDeviceName.trim(),
        session_rev: 0,
        chunk_size: this.coopChunkSize,
        max_fragment_mb: this.coopMaxFragmentMb,
        joined_at: Date.now(),
        participants: this.coopParticipants,
        merge_status: this.coopMergeStatus,
        notices: this.coopNotices.slice(),
        uploaded_fragment_ids: [],
        fragment_ids: {}
      };
    }
    this.coopUploading = true;
    this.coopError = '';
    this.coopUploadResult = '';
    this.coopUploadDone = 0;
    this.coopUploadTotal = 0;
    this.coopUploadPercent = 0;
    this.coopUploadText = '准备 PLY 并真实计算 SHA256…';
    try {
      const res: ScanFragmentUploadResult = await scanFragmentUploader.upload({
        session: rec,
        caseId: this.effectiveCaseId(),
        modelPath: this.modelPath,
        roomName: this.roomName,
        realLength: Number(this.realLength || '0'),
        realWidth: Number(this.realWidth || '0'),
        realHeight: Number(this.realHeight || '0'),
        onProgress: (p: ScanUploadProgress): void => {
          if (this.disposed) {
            return;
          }
          this.coopUploadDone = p.uploaded;
          this.coopUploadTotal = p.total;
          this.coopUploadPercent = p.percent;
          if (p.stage === 'preparing') {
            this.coopUploadText = '检查 PLY 格式，必要时转为 ASCII…';
          } else if (p.stage === 'hash') {
            this.coopUploadText = '真实计算文件 SHA256…';
          } else if (p.stage === 'uploading') {
            this.coopUploadText = `上传中 ${p.uploaded}/${p.total} 块（${p.percent}%）` +
              (p.resumed > 0 ? ` · 续传跳过已收 ${p.resumed} 块` : '');
          } else if (p.stage === 'finishing') {
            this.coopUploadText = '等待服务端校验片段（fragment_finish）…';
          }
        }
      });
      if (res.ok) {
        const extra: string = res.resumed_chunks > 0 ? ` · 续传跳过 ${res.resumed_chunks} 块` : '';
        const conv: string = res.ascii_converted ? ' · 已转 ASCII' : '';
        const fmt: string = res.format_error.length > 0 ? ` · 提示：${res.format_error}` : '';
        this.coopUploadResult = `${res.message} · ${res.chunks} 块${extra}${conv}${fmt}`;
        this.coopUploadPercent = 100;
        this.coopNote = '片段已上传并校验通过';
        await this.refreshCoopStatus();
        await this.refreshQueueCount();
        const du: Record<string, Object> = {};
        du['chunks'] = res.chunks;
        this.track('fragment_uploaded', 'ok', du, refs1('taskId', this.coopSessionId));
      } else if (res.queued) {
        this.coopUploadResult = res.message;
        this.coopNote = '已加入离线队列（scan_fragment），联网后自动 begin→续传缺片→finish';
        await this.refreshQueueCount();
        this.track('fragment_uploaded', 'queued', undefined, refs1('taskId', this.coopSessionId));
      } else {
        this.coopError = res.message;
        this.track('fragment_uploaded', 'failed', undefined, refs1('taskId', this.coopSessionId));
      }
    } catch (e) {
      this.coopError = `上传异常：${scanErrorText(e as Object)}`;
      this.track('fragment_uploaded', 'failed', undefined, refs1('taskId', this.coopSessionId));
    } finally {
      this.coopUploading = false;
    }
  }

  private async testConnection(): Promise<void> {
    this.connText = '正在连接 8767…';
    const req = http.createHttp();
    try {
      const res = await req.request(`${this.ingestBase()}/ping`, {
        method: http.RequestMethod.GET, header: this.authHeaders(),
        expectDataType: http.HttpDataType.STRING,
        connectTimeout: 5000, readTimeout: 8000
      });
      this.connText = res.responseCode === 200 ? '连接成功：' + String(res.result) : `连接失败 HTTP ${res.responseCode}`;
    } catch (e) {
      this.connText = '连接失败：' + JSON.stringify(e);
    } finally { req.destroy(); }
  }

  /** 从重建 PLY 自动量尺寸：抽样 x/y/z，2%–98% 分位求三轴包络（米） */
  private measureFromPly(bytes: Uint8Array): void {
    const n = bytes.length;
    if (n < 256) return;
    const scanMax: number = Math.min(n, 262144);
    let hEnd: number = -1;
    const needle: number[] = [101, 110, 100, 95, 104, 101, 97, 100, 101, 114]; // end_header
    for (let i = 0; i + needle.length <= scanMax; i++) {
      let ok = true;
      for (let j = 0; j < needle.length; j++) { if (bytes[i + j] !== needle[j]) { ok = false; break; } }
      if (ok) { hEnd = i + needle.length; break; }
    }
    if (hEnd < 0) return;
    const dec = util.TextDecoder.create('utf-8');
    const headText: string = dec.decodeToString(bytes.subarray(0, hEnd));
    const lines: string[] = headText.split('\n');
    let fmt: string = '';
    const elems: PlyElementInfo[] = [];
    let curElem: PlyElementInfo | null = null;
    for (const raw of lines) {
      const ln: string = raw.trim();
      if (ln.length === 0) { continue; }
      const p: string[] = ln.split(/\s+/);
      if (p[0] === 'format') {
        fmt = p[1] || '';
      } else if (p[0] === 'element') {
        const info: PlyElementInfo = {
          name: p[1] || '', count: parseInt(p[2], 10) || 0, propNames: [], propTypes: []
        };
        elems.push(info);
        curElem = info;
      } else if (p[0] === 'property' && curElem !== null) {
        if (p[1] === 'list') { return; }
        curElem.propTypes.push(p[1] || 'float');
        curElem.propNames.push(p[2] || '');
      }
    }
    // 支持 vertex 不是首个 element（前面可能有 camera/其他元素需要跳过）
    let vertexIndex: number = -1;
    for (let i = 0; i < elems.length; i++) {
      if (elems[i].name === 'vertex') {
        vertexIndex = i;
        break;
      }
    }
    if (vertexIndex < 0) { return; }
    const vertex: PlyElementInfo = elems[vertexIndex];
    const count: number = vertex.count;
    const propNames: string[] = vertex.propNames;
    const propTypes: string[] = vertex.propTypes;
    const xi: number = propNames.indexOf('x');
    const yi: number = propNames.indexOf('y');
    const zi: number = propNames.indexOf('z');
    if (xi < 0 || yi < 0 || zi < 0 || count < 10) { return; }
    const xs: number[] = [];
    const ys: number[] = [];
    const zs: number[] = [];
    const take = Math.min(count, 30000);
    const stepPt: number = Math.max(1, Math.floor(count / take));
    let dataOff: number = hEnd;
    while (dataOff < n && (bytes[dataOff] === 10 || bytes[dataOff] === 13)) { dataOff++; }
    if (fmt.indexOf('binary_little_endian') === 0 || fmt.indexOf('binary_big_endian') === 0) {
      const le: boolean = fmt.indexOf('little') > 0;
      let prefixBytes: number = 0;
      for (let i = 0; i < vertexIndex; i++) {
        const e: PlyElementInfo = elems[i];
        let rowSize: number = 0;
        for (const t of e.propTypes) {
          rowSize += this.plyTypeSize(t);
        }
        prefixBytes += rowSize * e.count;
      }
      dataOff += prefixBytes;
      if (dataOff >= n) { return; }
      const sizes: number[] = [];
      const offs: number[] = [];
      let acc = 0;
      for (let k = 0; k < propTypes.length; k++) {
        const sz: number = this.plyTypeSize(propTypes[k]);
        offs.push(acc); sizes.push(sz); acc += sz;
      }
      const row: number = acc;
      if (row <= 0) { return; }
      const dv = new DataView(bytes.buffer, bytes.byteOffset + dataOff, n - dataOff);
      const readF = (o: number, t: string): number => {
        if (t === 'double') { return dv.getFloat64(o, le); }
        if (t === 'float') { return dv.getFloat32(o, le); }
        if (t === 'uchar') { return dv.getUint8(o); }
        if (t === 'char') { return dv.getInt8(o); }
        if (t === 'short') { return dv.getInt16(o, le); }
        if (t === 'ushort') { return dv.getUint16(o, le); }
        if (t === 'uint') { return dv.getUint32(o, le); }
        if (t === 'int') { return dv.getInt32(o, le); }
        return 0;
      };
      for (let r = 0; r < count; r += stepPt) {
        const base: number = r * row;
        if (base + row > dv.byteLength) { break; }
        const xv: number = readF(base + offs[xi], propTypes[xi]);
        const yv: number = readF(base + offs[yi], propTypes[yi]);
        const zv: number = readF(base + offs[zi], propTypes[zi]);
        if (!isNaN(xv) && !isNaN(yv) && !isNaN(zv) && isFinite(xv) && isFinite(yv) && isFinite(zv)) {
          xs.push(xv);
          ys.push(yv);
          zs.push(zv);
        }
      }
    } else {
      const text: string = dec.decodeToString(bytes.subarray(dataOff));
      const tokens: string[] = text.split(/\s+/);
      let prefixTokens: number = 0;
      for (let i = 0; i < vertexIndex; i++) {
        const e: PlyElementInfo = elems[i];
        prefixTokens += e.propNames.length * e.count;
      }
      const stride: number = propNames.length;
      for (let r = 0; r < count; r += stepPt) {
        const base: number = prefixTokens + r * stride;
        if (base + stride > tokens.length) { break; }
        const xv: number = parseFloat(tokens[base + xi]);
        const yv: number = parseFloat(tokens[base + yi]);
        const zv: number = parseFloat(tokens[base + zi]);
        if (!isNaN(xv) && !isNaN(yv) && !isNaN(zv) && isFinite(xv) && isFinite(yv) && isFinite(zv)) {
          xs.push(xv);
          ys.push(yv);
          zs.push(zv);
        }
      }
    }
    if (xs.length < 8) { return; }
    xs.sort((a: number, b: number): number => a - b);
    ys.sort((a: number, b: number): number => a - b);
    zs.sort((a: number, b: number): number => a - b);
    const qt = (v: number[], p: number): number => {
      const k: number = Math.round(p * (v.length - 1));
      return v[Math.min(v.length - 1, Math.max(0, k))];
    };
    const ex: number = qt(xs, 0.98) - qt(xs, 0.02);
    const ey: number = qt(ys, 0.98) - qt(ys, 0.02);
    const ez: number = qt(zs, 0.98) - qt(zs, 0.02);
    const exts: number[] = [ex, ey, ez];
    exts.sort((a: number, b: number): number => b - a);
    const L: number = exts[0];
    const W: number = exts[1];
    const H: number = exts[2];
    if (!(L > 0.3)) { return; }
    this.realLength = L.toFixed(2);
    this.realWidth = W.toFixed(2);
    this.realHeight = H.toFixed(2);
    this.autoSizeNote = `未获得 AR 实时测距，已按点云包络自动量取尺寸：${L.toFixed(2)}×${W.toFixed(2)}×${H.toFixed(2)} 米`;
  }

  private plyTypeSize(t: string): number {
    if (t === 'double') { return 8; }
    if (t === 'float' || t === 'int' || t === 'uint') { return 4; }
    if (t === 'short' || t === 'ushort') { return 2; }
    return 1;
  }

  private async syncModel(): Promise<void> {
    if (this.modelPath.length === 0 || this.syncing) return;
    this.syncing = true; this.syncNote = '';
    const CHUNK: number = 512 * 1024;
    const MAX_SINGLE: number = 6 * 1024 * 1024;
    let size: number = 0;
    let readTotal: number = 0;
    let all: Uint8Array = new Uint8Array(0);
    let fileReady: boolean = false;
    try {
      const cid = this.effectiveCaseId();
      if (cid.length === 0) { this.syncNote = '请先填写关联案件编号/ID'; return; }
      // 1) 顺序读取整份 PLY：每次读 512KB 的 ArrayBuffer，拼出完整字节供 8767 整文件入库
      const f = fs.openSync(this.modelPath, fs.OpenMode.READ_ONLY);
      try {
        size = fs.statSync(f.fd).size;
        if (size <= 0) { this.syncNote = '模型文件为空，跳过同步'; return; }
        all = new Uint8Array(size);
        while (readTotal < size) {
          const want: number = Math.min(CHUNK, size - readTotal);
          const chunkAb = new ArrayBuffer(want);
          // 关键：readSync 的 offset 相对当前 filePointer，绝不能传绝对偏移；这里只给 length，顺序读
          const n: number = fs.readSync(f.fd, chunkAb, { length: want });
          if (n <= 0) break;
          const src = new Uint8Array(chunkAb);
          all.set(n === want ? src : src.subarray(0, n), readTotal);
          readTotal += n;
        }
      } finally { fs.closeSync(f); }
      if (readTotal !== size) { this.syncNote = `模型读取不完整（${readTotal}/${size} 字节），已取消同步`; return; }
      fileReady = true;
      // AR 实时测距缺数据时，直接从 PLY 点云包络自动量真实尺寸（AR 世界单位为米）
      if (Number(this.realLength || '0') < 0.3) {
        try { this.measureFromPly(all); } catch (e) { /* 估算失败不阻塞同步 */ }
      }
      const buf: ArrayBuffer = all.buffer as ArrayBuffer;
      const modelName: string = `现场3DGS-${this.roomName || '未命名'}`;
      // 2) 保留原有 8767 整文件入库
      const name = encodeURIComponent(`${modelName}.ply`);
      const url = `${this.ingestBase()}/ingest/file?case_id=${encodeURIComponent(cid)}&name=${name}`;
      let ingestOk: boolean = false;
      let ingestCode: number = 0;
      const req = http.createHttp();
      try {
        const res = await req.request(url, {
          method: http.RequestMethod.POST,
          header: this.binHeaders(),
          extraData: buf,
          expectDataType: http.HttpDataType.STRING,
          connectTimeout: 15000,
          readTimeout: 120000
        });
        ingestOk = res.responseCode === 200;
        ingestCode = res.responseCode;
        this.syncNote = ingestOk ? '已同步到犀照 Agent 文件库' : `同步失败 HTTP ${res.responseCode}`;
      } finally { req.destroy(); }
      // 3) 注册到 8766 的 scene_models：≤6MB 单次上传，>6MB 分块上传
      let modelOk: boolean = false;
      if (size <= MAX_SINGLE) {
        try {
          const b64: string = new util.Base64Helper().encodeToStringSync(all);
          const body: string = JSON.stringify({
            case_id: cid,
            name: modelName,
            ply_base64: b64,
            real_length: Number(this.realLength || '0'),
            real_width: Number(this.realWidth || '0'),
            real_height: Number(this.realHeight || '0')
          });
          await this.postAgentJson('/scene/model_upload', body, 120000);
          modelOk = true;
        } catch (e2) {
          this.syncNote = '现场模型上传失败（8766）：' +
            (e2 instanceof Error ? (e2 as Error).message : JSON.stringify(e2));
        }
      } else {
        try {
          // 3.1 开始分块上传
          const beginBody: string = JSON.stringify({ case_id: cid, name: modelName });
          const beginText: string = await this.postAgentJson('/scene/model_begin', beginBody, 30000);
          const beginObj = JSON.parse(beginText) as Record<string, Object>;
          const uploadId: string = String(beginObj['upload_id'] ?? '');
          if (uploadId.length === 0) { throw new Error('model_begin 未返回 upload_id'); }
          // 3.2 逐块顺序发送（await 串行，避免并发压垮单线程后端）
          let received: number = 0;
          for (let off = 0; off < size; off += CHUNK) {
            const len: number = Math.min(CHUNK, size - off);
            const piece: Uint8Array = all.subarray(off, off + len);
            const chunkB64: string = new util.Base64Helper().encodeToStringSync(piece);
            const chunkBody: string = JSON.stringify({ upload_id: uploadId, chunk_base64: chunkB64 });
            const chunkText: string = await this.postAgentJson('/scene/model_chunk', chunkBody, 120000);
            let got: number = received + len;
            if (chunkText.length > 0) {
              try {
                const co = JSON.parse(chunkText) as Record<string, Object>;
                const r = co['received'];
                if (r !== undefined && r !== null) { got = Number(r); }
              } catch (pe) { /* 非 JSON 回执按已发长度累计 */ }
            }
            received = got;
          }
          // 3.3 完成上传并写入真实尺寸
          const finishBody: string = JSON.stringify({
            upload_id: uploadId,
            real_length: Number(this.realLength || '0'),
            real_width: Number(this.realWidth || '0'),
            real_height: Number(this.realHeight || '0')
          });
          const finishText: string = await this.postAgentJson('/scene/model_finish', finishBody, 60000);
          let modelPath: string = '';
          if (finishText.length > 0) {
            const finishObj = JSON.parse(finishText) as Record<string, Object>;
            modelPath = String(finishObj['model_path'] ?? '');
          }
          this.syncNote = `已同步并分块注册现场模型（${(size / (1024 * 1024)).toFixed(1)}MB，已接收 ${received} 字节）` +
            (modelPath.length > 0 ? `，${modelPath}` : '');
          modelOk = true;
        } catch (e3) {
          this.syncNote = '现场模型分块注册失败（8766）：' +
            (e3 instanceof Error ? (e3 as Error).message : JSON.stringify(e3));
        }
      }
      if (ingestOk && modelOk) {
        await syncQueue.removeModelSync(cid);
        if (size <= MAX_SINGLE) {
          this.syncNote = '已同步到犀照文件库并注册现场模型';
        }
        const dm: Record<string, Object> = {};
        dm['bytes'] = size;
        dm['model'] = modelName;
        this.track('model_uploaded', 'ok', dm, refs1('taskId', cid));
      } else if (fileReady) {
        const reason: string = !ingestOk ? `同步失败 HTTP ${ingestCode}` : '现场模型注册失败';
        await this.enqueueModelSync(cid, modelName, reason);
        this.track('model_uploaded', 'queued', undefined, refs1('taskId', cid));
      }
    } catch (e) {
      this.syncNote = `同步失败：${JSON.stringify(e)}`;
      this.track('model_uploaded', 'failed');
      // 网络异常时本地模型仍可用，加入离线队列待联网自动重传
      const cid2: string = this.effectiveCaseId();
      if (fileReady && cid2.length > 0 && this.modelPath.length > 0) {
        await this.enqueueModelSync(cid2, `现场3DGS-${this.roomName || '未命名'}`, '同步失败');
      }
    } finally { this.syncing = false; }
  }

  /** 向 8766（this.agentBase）发送 JSON POST；非 200 抛错，返回响应文本（可能为空） */
  private async postAgentJson(path: string, body: string, readTimeout: number): Promise<string> {
    const req = http.createHttp();
    try {
      const res = await req.request(`${this.agentBase}${path}`, {
        method: http.RequestMethod.POST,
        header: this.jsonHeaders(),
        extraData: body,
        expectDataType: http.HttpDataType.STRING,
        connectTimeout: 15000,
        readTimeout
      });
      const text: string = res.result === undefined || res.result === null ? '' : String(res.result);
      if (res.responseCode !== 200) {
        throw new Error(`${path} HTTP ${res.responseCode}` + (text.length > 0 ? `：${text.substring(0, 120)}` : ''));
      }
      return text;
    } finally { req.destroy(); }
  }

  private async loadAnnotations(): Promise<void> {
    const cid: string = this.effectiveCaseId();
    if (cid.length === 0) return;
    // 先读本地缓存，离线时标注立即可用
    const cache: LocalSceneCache | null = this.readSceneCache(cid);
    if (cache !== null) {
      this.annotations = cache.annotations;
      if (cache.params !== undefined && this.localParams === null) {
        this.localParams = cache.params;
      }
    }
    const req = http.createHttp();
    try {
      const res = await req.request(`${this.agentBase}/scene/annotations?case_id=${encodeURIComponent(cid)}`, {
        method: http.RequestMethod.GET, header: this.authHeaders(),
        expectDataType: http.HttpDataType.STRING, connectTimeout: 8000, readTimeout: 15000
      });
      if (res.responseCode === 200) {
        if (this.effectiveCaseId() !== cid) { return; }
        const obj = JSON.parse(res.result as string) as Record<string, Object>;
        const arr = obj['annotations'] as ScanAnnotation[];
        const server: ScanAnnotation[] = Array.isArray(arr) ? arr : [];
        const sigs: Set<string> = new Set<string>();
        for (const s of server) {
          sigs.add(this.annoSignature(s));
        }
        const merged: ScanAnnotation[] = server.slice();
        if (cache !== null) {
          for (const loc of cache.annotations) {
            if (loc.id.startsWith('local_') && !sigs.has(this.annoSignature(loc))) {
              merged.push(loc);
            }
          }
        }
        this.annotations = merged;
        this.persistSceneCache();
      }
    } catch (e) {
      // 离线：保留本地缓存中的标注
    } finally { req.destroy(); }
  }

  /** 应用一份现场模型参数（服务端 metadata 或本地缓存） */
  private applyModelMeta(m: Record<string, Object>): void {
    // 仅覆盖有值的字段，保留本地 AR 实测值不被空串清空
    const rl: string = String(m['real_length'] ?? '');
    const rw: string = String(m['real_width'] ?? '');
    const rh: string = String(m['real_height'] ?? '');
    if (Number(rl) > 0) { this.realLength = rl; }
    if (Number(rw) > 0) { this.realWidth = rw; }
    if (Number(rh) > 0) { this.realHeight = rh; }
    const env: string = String(m['environment'] ?? '');
    if (env.length > 0) { this.envText = env; }
    const weather: string = String(m['weather'] ?? '');
    if (weather.length > 0) { this.weatherText = weather; }
    const incidentTime: string = String(m['incident_time'] ?? '');
    if (incidentTime.length > 0) { this.incidentTime = incidentTime; }
    const lighting: string = String(m['lighting'] ?? '');
    if (lighting.length > 0) { this.lightingText = lighting; }
    this.transformJson = JSON.stringify({
      scale_x: Number(m['scale_x'] ?? 1), scale_y: Number(m['scale_y'] ?? 1), scale_z: Number(m['scale_z'] ?? 1),
      rotation_x: Number(m['rotation_x'] ?? 0), rotation_y: Number(m['rotation_y'] ?? 0), rotation_z: Number(m['rotation_z'] ?? 0),
      offset_x: Number(m['offset_x'] ?? 0), offset_y: Number(m['offset_y'] ?? 0), offset_z: Number(m['offset_z'] ?? 0)
    });
  }

  /** 加载已有现场模型参数；优先服务端，失败回退本地缓存（离线可用） */
  private async loadModelParams(): Promise<boolean> {
    const cid: string = this.effectiveCaseId();
    if (cid.length === 0) return false;
    const cache: LocalSceneCache | null = this.readSceneCache(cid);
    let localMeta: Record<string, Object> | null = null;
    if (cache !== null && cache.params !== undefined) {
      localMeta = cache.params;
      this.localParams = cache.params;
    }
    const req = http.createHttp();
    try {
      const res = await req.request(`${this.agentBase}/scene/annotations?case_id=${encodeURIComponent(cid)}`, {
        method: http.RequestMethod.GET, header: this.authHeaders(),
        expectDataType: http.HttpDataType.STRING, connectTimeout: 8000, readTimeout: 15000
      });
      if (res.responseCode === 200) {
        if (this.effectiveCaseId() !== cid) { return false; }
        const obj = JSON.parse(res.result as string) as Record<string, Object>;
        const arr = obj['annotations'] as ScanAnnotation[];
        if (Array.isArray(arr)) {
          for (let i = arr.length - 1; i >= 0; i--) {
            const a = arr[i];
            if (a.kind !== 'reconstruction' || a.metadata === undefined) continue;
            const m = a.metadata as Record<string, Object>;
            this.applyModelMeta(m);
            this.localParams = this.toRecord(m);
            this.persistSceneCache();
            this.modelNote = '已加载现场真实参数';
            return true;
          }
        }
      }
    } catch (e) {
      // 网络失败回退本地缓存
    } finally { req.destroy(); }
    if (localMeta !== null) {
      this.applyModelMeta(localMeta);
      this.modelNote = '已从本地缓存加载现场参数（离线可用）';
      return true;
    }
    return false;
  }

  private async persistModelParamsOffline(cid: string, bodyRec: Record<string, Object>, reason: string): Promise<void> {
    try {
      await syncQueue.enqueue('scene_annotation', { 'endpoint': '/scene/annotation', 'body': bodyRec });
      this.modelNote = `${reason}：已离线保存，联网自动重传`;
      await this.refreshQueueCount();
    } catch (e) {
      this.modelNote = `${reason}：离线队列写入失败：${JSON.stringify(e)}`;
    }
  }

  private async saveModelParams(): Promise<void> {
    const cid: string = this.effectiveCaseId();
    if (cid.length === 0) { this.modelNote = '请先关联案件'; return; }
    const length = Number(this.realLength || '0');
    const width = Number(this.realWidth || '0');
    const height = Number(this.realHeight || '0');
    // 以最长边作为模型统一基准缩放；非均匀比例可在 metadata 中留档
    let sx = 1;
    if (length > 0.1) sx = Math.max(0.05, Math.min(20, length / 6.0));
    const meta: SceneModelMeta = {
      'model_path': this.modelPath,
      'real_length': length, 'real_width': width, 'real_height': height,
      'scale_x': sx, 'scale_y': sx, 'scale_z': sx,
      'rotation_x': 0, 'rotation_y': 0, 'rotation_z': 0,
      'offset_x': 0, 'offset_y': 0, 'offset_z': 0,
      'environment': this.envText, 'weather': this.weatherText,
      'incident_time': this.incidentTime, 'lighting': this.lightingText
    };
    const paramUid: string = `model_param_${cid}`;
    const body: SceneModelBody = {
      case_id: cid, kind: 'reconstruction', label: '现场模型参数',
      x: 0.5, y: 0.5, z: 0.5, note: `真实尺寸 ${length}×${width}×${height} 米；案发时间 ${this.incidentTime}；环境 ${this.envText}；天气 ${this.weatherText}；光照 ${this.lightingText}`,
      metadata: meta, uid: paramUid, client_id: paramUid
    };
    const metaRec: Record<string, Object> = this.toRecord(meta);
    const bodyRec: Record<string, Object> = this.toRecord(body);
    // 无论在线与否先应用并本地落盘，确保离线可用
    this.transformJson = JSON.stringify({
      scale_x: sx, scale_y: sx, scale_z: sx,
      rotation_x: 0, rotation_y: 0, rotation_z: 0,
      offset_x: 0, offset_y: 0, offset_z: 0
    });
    this.localParams = metaRec;
    this.persistSceneCache();
    const req = http.createHttp();
    try {
      const res = await req.request(`${this.agentBase}/scene/annotation`, {
        method: http.RequestMethod.POST, header: this.jsonHeaders(),
        extraData: JSON.stringify(body), expectDataType: http.HttpDataType.STRING,
        connectTimeout: 8000, readTimeout: 15000
      });
      let saveOk: boolean = res.responseCode === 200 || res.responseCode === 201;
      if (saveOk) {
        const respText: string = res.result === undefined || res.result === null ? '' : String(res.result);
        if (respText.trim().startsWith('{')) {
          try {
            const ro = JSON.parse(respText) as Record<string, Object>;
            if (ro['ok'] === false) { saveOk = false; }
          } catch (pe) { /* 非 JSON 按 HTTP 状态处理 */ }
        }
      }
      if (saveOk) {
        this.modelNote = '真实尺寸/环境参数已保存，Agent 可引用';
        promptAction.showToast({ message: '现场参数已保存' });
        await syncQueue.removeSceneParams(cid);
        this.track('params_saved', 'ok', undefined, refs1('taskId', cid));
      } else {
        await this.persistModelParamsOffline(cid, bodyRec, `保存失败 HTTP ${res.responseCode}`);
        this.track('params_saved', 'queued', undefined, refs1('taskId', cid));
      }
    } catch (e) {
      await this.persistModelParamsOffline(cid, bodyRec, `保存失败（${JSON.stringify(e)}）`);
      this.track('params_saved', 'queued', undefined, refs1('taskId', cid));
    } finally { req.destroy(); }
  }

  private pendingAnnotations(): ScanAnnotation[] {
    const out: ScanAnnotation[] = [];
    for (const a of this.annotations) if (a.x < 0) out.push(a);
    return out;
  }

  private placedAnnotations(): ScanAnnotation[] {
    const out: ScanAnnotation[] = [];
    for (const a of this.annotations) if (a.x >= 0) out.push(a);
    return out;
  }

  /** 要素类别配色（证物/尸体/痕迹/手绘图/照片…） */
  private annoColor(kind: string): string {
    if (kind.indexOf('证物') >= 0 || kind.indexOf('evidence') >= 0) return '#e5484d';
    if (kind.indexOf('尸体') >= 0 || kind.indexOf('body') >= 0 || kind.indexOf('corpse') >= 0) return '#8b5cf6';
    if (kind.indexOf('痕迹') >= 0 || kind.indexOf('trace') >= 0 || kind.indexOf('血迹') >= 0 ||
      kind.indexOf('指纹') >= 0 || kind.indexOf('足迹') >= 0) return '#f59e0b';
    if (kind.indexOf('手绘') >= 0 || kind.indexOf('sketch') >= 0) return '#0aa3a3';
    if (kind.indexOf('照片') >= 0 || kind.indexOf('photo') >= 0 || kind.indexOf('img') >= 0) return '#2f6bff';
    return '#64748b';
  }

  private sel(): ScanAnnotation | null {
    if (this.selectedAnnoId.length === 0) return null;
    for (const a of this.annotations) { if (a.id === this.selectedAnnoId) return a; }
    return null;
  }
  private hasSel(): boolean { return this.sel() !== null; }
  private selKind(): string { const a = this.sel(); return a !== null ? a.kind : ''; }
  private selLabel(): string {
    const a = this.sel();
    if (a === null) return '要素';
    return a.label.length > 0 ? a.label : a.kind;
  }
  private selNote(): string { const a = this.sel(); return a !== null ? a.note : ''; }
  private selX(): number { const a = this.sel(); return a !== null ? a.x : 0; }
  private selY(): number { const a = this.sel(); return a !== null ? a.y : 0; }
  private selZ(): number { const a = this.sel(); return a !== null ? a.z : 0; }
  private selItemId(): string {
    const a = this.sel();
    if (a === null) return '';
    const k: number = a.note.indexOf('[证物:');
    if (k < 0) return '';
    const e: number = a.note.indexOf(']', k);
    if (e < 0) return '';
    return a.note.substring(k + 4, e);
  }
  private hasSelItem(): boolean { return this.selItemId().length > 0; }
  private viewSelItem(): void {
    const id: string = this.selItemId();
    if (id.length === 0) return;
    const it: SceneItem | undefined = this.items.find((x: SceneItem): boolean => x.id === id);
    if (it !== undefined) { this.viewItem(it); }
  }

  private applyLocalPlacement(nx: number, ny: number): void {
    const updated: ScanAnnotation[] = [];
    for (const a of this.annotations) {
      if (a.id === this.placingId) {
        const next: ScanAnnotation = {
          id: a.id, kind: a.kind, label: a.label, x: nx, y: ny, z: 0.5, note: a.note
        };
        if (a.metadata !== undefined) { next.metadata = a.metadata; }
        updated.push(next);
      } else updated.push(a);
    }
    this.annotations = updated;
    this.persistSceneCache();
  }

  private async placePending(nx: number, ny: number): Promise<void> {
    if (this.placingId.length === 0) return;
    const placingId: string = this.placingId;
    const placingLabel: string = this.placingLabel;
    const body: PlaceBody = {
      id: placingId, x: nx, y: ny, z: 0.5, status: 'placed',
      uid: placingId, client_id: placingId
    };
    const bodyRec: Record<string, Object> = this.toRecord(body);
    // 本地离线标注（尚未同步到服务端）只更新本地坐标
    if (placingId.startsWith('local_')) {
      this.applyLocalPlacement(nx, ny);
      this.syncNote = `已落位：${placingLabel}`;
      this.placingId = ''; this.placingLabel = '';
      this.annotateMode = false;
      return;
    }
    const req = http.createHttp();
    try {
      const res = await req.request(`${this.agentBase}/scene/annotation/update`, {
        method: http.RequestMethod.POST, header: this.jsonHeaders(),
        extraData: JSON.stringify(body), expectDataType: http.HttpDataType.STRING,
        connectTimeout: 8000, readTimeout: 15000
      });
      this.applyLocalPlacement(nx, ny);
      this.placingId = ''; this.placingLabel = '';
      this.annotateMode = false;
      if (res.responseCode === 200) {
        this.syncNote = `已落位：${placingLabel}`;
      } else {
        await this.enqueueSceneAnnotation('/scene/annotation/update', bodyRec, `落位「${placingLabel}」`);
      }
    } catch (e) {
      this.applyLocalPlacement(nx, ny);
      this.placingId = ''; this.placingLabel = '';
      this.annotateMode = false;
      await this.enqueueSceneAnnotation('/scene/annotation/update', bodyRec, `落位「${placingLabel}」`);
    } finally { req.destroy(); }
  }

  /** 标注保存后立即触发犀照主动编排（/agent/tick），让后端马上跑相关 Agent */
  private triggerOrchestrate(): void {
    try {
      const req = http.createHttp();
      req.request(`${this.agentBase}/agent/tick`, {
        method: http.RequestMethod.GET, header: this.authHeaders(),
        expectDataType: http.HttpDataType.STRING,
        connectTimeout: 4000,
        readTimeout: 8000
      }).then((r: http.HttpResponse): void => { req.destroy(); })
        .catch((e: Error): void => { req.destroy(); });
    } catch (e) { /* ignore */ }
  }

  private async addAnnotation(): Promise<void> {
    if (this.effectiveCaseId().length === 0) { this.syncNote = '请先选择或关联案件'; return; }
    if (this.annoLabel.trim().length === 0) { this.syncNote = '请填写标注标签'; return; }
    const noteRef: string = this.annoNote.trim() +
      (this.linkingItemId.length > 0 ? ` [证物:${this.linkingItemId}]` : '');
    const annoUid: string = `ann_${Date.now()}_${Math.floor(Math.random() * 100000)}`;
    const body: ScanAnnoBody = {
      case_id: this.effectiveCaseId(), kind: this.mapKind(this.annoKind), label: this.annoLabel.trim(),
      x: this.annoX, y: this.annoY, z: 0.5, note: noteRef,
      uid: annoUid, client_id: annoUid
    };
    if (this.linkingItemId.length > 0) { body.evidence_id = this.linkingItemId; }
    const bodyRec: Record<string, Object> = this.toRecord(body);
    const req = http.createHttp();
    try {
      const res = await req.request(`${this.agentBase}/scene/annotation`, {
        method: http.RequestMethod.POST, header: this.jsonHeaders(),
        extraData: JSON.stringify(body), expectDataType: http.HttpDataType.STRING,
        connectTimeout: 8000, readTimeout: 15000
      });
      let annOk: boolean = res.responseCode === 200 || res.responseCode === 201;
      if (annOk) {
        const respText: string = res.result === undefined || res.result === null ? '' : String(res.result);
        if (respText.trim().startsWith('{')) {
          try {
            const ro = JSON.parse(respText) as Record<string, Object>;
            if (ro['ok'] === false) { annOk = false; }
          } catch (pe) { /* 非 JSON 按 HTTP 状态处理 */ }
        }
      }
      if (annOk) {
        this.annoLabel = ''; this.annoNote = ''; this.annotateMode = false;
        this.linkingItemId = '';
        this.syncNote = '标注已保存并同步';
        this.triggerOrchestrate();
        this.loadAnnotations();
      } else {
        await this.saveAnnotationOffline(body, bodyRec, `标注保存失败 HTTP ${res.responseCode}`);
      }
    } catch (e) {
      await this.saveAnnotationOffline(body, bodyRec, '网络不可用');
    } finally { req.destroy(); }
  }

  /** 离线保存标注：写入本地标注列表与缓存，并加入同步队列 */
  private async saveAnnotationOffline(body: ScanAnnoBody, bodyRec: Record<string, Object>, reason: string): Promise<void> {
    const localId: string = `local_${body.uid.length > 0 ? body.uid : `${Date.now()}`}`;
    const localAnno: ScanAnnotation = {
      id: localId,
      kind: body.kind,
      label: body.label,
      x: body.x,
      y: body.y,
      z: body.z,
      note: body.note
    };
    this.annotations = this.annotations.concat([localAnno]);
    this.persistSceneCache();
    this.annoLabel = ''; this.annoNote = ''; this.annotateMode = false;
    this.linkingItemId = '';
    await this.enqueueSceneAnnotation('/scene/annotation', bodyRec, `标注「${body.label}」（${reason}）`);
  }

  @Builder
  ViewerOverlay() {
    Stack({ alignContent: Alignment.TopStart }) {
      ModelViewer({ modelsJson: JSON.stringify([{ path: this.modelPath, room: this.roomName }]), transformJson: this.transformJson })
      ForEach(this.annotations, (a: ScanAnnotation) => {
        if (a.x >= 0) {
          Row({ space: 4 }) {
            Circle().width(8).height(8).fill(this.annoColor(a.kind))
            Text(a.label.length > 0 ? a.label : a.kind)
              .fontSize(this.selectedAnnoId === a.id ? 12 : 9)
              .fontColor('#FFFFFF')
          }
          .padding({ left: 6, right: 6, top: 3, bottom: 3 })
          .backgroundColor(this.selectedAnnoId === a.id ? this.annoColor(a.kind) : 'rgba(15,23,42,0.62)')
          .borderRadius(9)
          .border(this.selectedAnnoId === a.id ? { width: 2, color: '#FFFFFF' } : { width: 0, color: 'transparent' })
          .shadow(this.selectedAnnoId === a.id ? { radius: 14, color: this.annoColor(a.kind) } : { radius: 0, color: 'transparent' })
          .position({ x: `${Math.max(0, Math.min(100, a.x * 100))}%`, y: `${Math.max(0, Math.min(100, a.y * 100))}%` })
          .onClick((): void => {
            this.selectedAnnoId = this.selectedAnnoId === a.id ? '' : a.id;
          })
        }
      }, (a: ScanAnnotation) => a.id)
      if (this.annotateMode) {
        Column()
          .width('100%').height('100%')
          .backgroundColor('rgba(47,107,255,0.06)')
          .onClick((e: ClickEvent) => {
            this.annoX = Math.max(0, Math.min(1, e.x / Math.max(1, this.previewW)));
            this.annoY = Math.max(0, Math.min(1, e.y / Math.max(1, this.previewH)));
            this.syncNote = `已选位置 ${(this.annoX * 100).toFixed(0)}%, ${(this.annoY * 100).toFixed(0)}%`;
          })
      }
    }
    .width('100%').height(360)
    .onAreaChange((_o: Area, n: Area) => {
      const w = parseFloat(n.width.toString()); const h = parseFloat(n.height.toString());
      if (!isNaN(w) && w > 0) this.previewW = w;
      if (!isNaN(h) && h > 0) this.previewH = h;
    })
  }

  @Builder
  SelectedInfo() {
    Column({ space: 6 }) {
      Row({ space: 8 }) {
        Text(this.selKind())
          .fontSize(12).fontColor('#FFFFFF')
          .backgroundColor(this.annoColor(this.selKind()))
          .borderRadius(8).padding({ left: 8, right: 8, top: 3, bottom: 3 })
        Text(this.selLabel())
          .fontSize(14).fontWeight(FontWeight.Medium).fontColor(Theme.TEXT_PRIMARY).layoutWeight(1)
        Text('关闭')
          .fontSize(11).fontColor(Theme.TEXT_TERTIARY)
          .onClick((): void => { this.selectedAnnoId = ''; })
      }
      .width('100%')
      if (this.selNote().length > 0) {
        Text(`备注：${this.selNote()}`).fontSize(12).fontColor(Theme.TEXT_SECONDARY).width('100%')
      }
      Text(`位置（视图归一化）：${(this.selX() * 100).toFixed(1)}% , ${(this.selY() * 100).toFixed(1)}% · z=${this.selZ().toFixed(2)}`)
        .fontSize(10).fontColor(Theme.TEXT_TERTIARY).width('100%')
      Text(`关联案件：${this.effectiveCaseId().length > 0 ? this.effectiveCaseId() : '未关联'}`)
        .fontSize(10).fontColor(Theme.TEXT_TERTIARY).width('100%')
      if (this.hasSelItem()) {
        Text('查看关联证物模型')
          .fontSize(12).fontColor('#FFFFFF')
          .padding({ left: 12, right: 12, top: 6, bottom: 6 })
          .backgroundColor(Theme.QUANTUM_BLUE).borderRadius(9)
          .onClick((): void => { this.viewSelItem(); })
      }
    }
    .width('100%').padding(12)
    .backgroundColor(Theme.GLASS_CARD).borderRadius(14)
    .border({ width: 1, color: Theme.GLASS_BORDER })
  }

  @Builder
  CoopSection() {
    Column({ space: 8 }) {
      Row({ space: 6 }) {
        Text('协同扫描（多设备片段上传）').fontSize(13).fontWeight(FontWeight.Bold).fontColor(Theme.TEXT_PRIMARY).layoutWeight(1)
        if (this.coopJoined) {
          Text('已加入').fontSize(10).fontColor(Theme.SUCCESS)
        }
      }.width('100%')
      if (!this.coopJoined) {
        TextInput({ placeholder: '输入桌面端显示的加入码', text: this.coopJoinCode })
          .onChange((v: string): void => { this.coopJoinCode = v; })
        TextInput({ placeholder: '设备名（如 勘查手机A）', text: this.coopDeviceName })
          .onChange((v: string): void => { this.coopDeviceName = v; })
        Button(this.coopJoining ? '加入中…' : '加入协同会话')
          .width('100%').height(36).type(ButtonType.Capsule)
          .backgroundColor(Theme.QUANTUM_BLUE).fontColor('#FFFFFF')
          .enabled(!this.coopJoining)
          .onClick((): void => { void this.joinCoop(); })
        if (this.modelPath.length > 0) {
          Text('当前已有重建 PLY；加入协同会话后可上传片段').fontSize(10).fontColor(Theme.TEXT_TERTIARY).width('100%')
        }
      } else {
        Text(`会话 ${this.coopSessionId}`).fontSize(11).fontColor(Theme.TEXT_PRIMARY).width('100%')
        Text(`设备 ${this.coopDeviceId.length > 0 ? this.coopDeviceId : '-'} · 分片 ${this.coopSliceLabel.length > 0 ? this.coopSliceLabel : '-'} · ${this.coopDeviceName}`)
          .fontSize(10).fontColor(Theme.TEXT_SECONDARY).width('100%')
        Text(`参与方 ${this.coopParticipants} · 合并状态 ${this.coopMergeStatus.length > 0 ? this.coopMergeStatus : '未知'} · 采集 ${this.coopFrameCount} 帧 · 阶段 ${this.coopPhase}`)
          .fontSize(11).fontColor(Theme.TEXT_SECONDARY).width('100%')
        if (this.coopHbText.length > 0) {
          Text(this.coopHbText).fontSize(10).fontColor(Theme.TEXT_TERTIARY).width('100%')
        }
        if (this.coopNotices.length > 0) {
          ForEach(this.coopNotices.slice(0, 4), (n: string, idx: number) => {
            Text(`通知：${n}`).fontSize(10).fontColor(Theme.WARNING).width('100%')
              .maxLines(1).textOverflow({ overflow: TextOverflow.Ellipsis })
          }, (n: string, idx: number): string => `${idx}_${n}`)
        }
        Row({ space: 8 }) {
          Button(this.coopStatusRefreshing ? '刷新中…' : '刷新协同状态')
            .layoutWeight(1).height(34).type(ButtonType.Capsule)
            .backgroundColor(Theme.GLASS_STRONG).fontColor(Theme.TEXT_PRIMARY)
            .enabled(!this.coopStatusRefreshing)
            .onClick((): void => { void this.refreshCoopStatus(); })
          if (this.modelPath.length > 0) {
            Button(this.coopUploading ? '上传中…' : '上传片段到协同会话')
              .layoutWeight(1).height(34).type(ButtonType.Capsule)
              .backgroundColor(Theme.ACCENT_PURPLE).fontColor('#FFFFFF')
              .enabled(!this.coopUploading)
              .onClick((): void => { void this.uploadCoopFragment(); })
          }
        }.width('100%')
        Text('清除本机会话并重新加入')
          .fontSize(10).fontColor(Theme.WARNING)
          .onClick((): void => { this.clearCoopSession(); })
        if (this.queueSessionInvalid > 0) {
          Text(`有 ${this.queueSessionInvalid} 条协同片段任务因会话失效暂停：请清除本机会话后重新加入，或删除旧任务重新上传`)
            .fontSize(10).fontColor(Theme.WARNING).width('100%')
        }
        if (this.coopUploading || this.coopUploadTotal > 0) {
          Progress({ value: this.coopUploadPercent, total: 100, type: ProgressType.Linear }).width('100%')
          Text(this.coopUploadText).fontSize(10).fontColor(Theme.QUANTUM_BLUE).width('100%')
        }
        if (this.coopUploadResult.length > 0) {
          Text(this.coopUploadResult).fontSize(10).fontColor(Theme.SUCCESS).width('100%')
        }
        if (this.coopStatusText.length > 0) {
          Text(this.coopStatusText).fontSize(11).fontColor(Theme.TEXT_SECONDARY).width('100%')
        }
        if (this.coopFragments.length > 0) {
          ForEach(this.coopFragments, (line: string, idx: number) => {
            Text(`· ${line}`).fontSize(10).fontColor(Theme.TEXT_SECONDARY).width('100%')
              .maxLines(1).textOverflow({ overflow: TextOverflow.Ellipsis })
          }, (line: string, idx: number): string => `${idx}_${line}`)
        }
      }
      if (this.coopNote.length > 0) {
        Text(this.coopNote).fontSize(10).fontColor(Theme.TEXT_SECONDARY).width('100%')
      }
      if (this.coopError.length > 0) {
        Text(this.coopError).fontSize(10).fontColor(Theme.ERROR).width('100%')
      }
    }
    .width('100%').padding(10)
    .backgroundColor(Theme.GLASS_CARD).borderRadius(12)
    .border({ width: 1, color: Theme.GLASS_BORDER })
  }

  build() {
    if (this.showCaptureCenter) {
      CaptureCenter({
        caseId: this.effectiveCaseId(),
        caseLabel: this.caseSelectedLabel(),
        cases: this.cases,
        casesNote: this.casesNote,
        casesLoading: this.casesLoading,
        onRefreshCases: (): void => { this.loadCases(); },
        onPickCase: (id: string): void => { this.pickCaseFromCapture(id); },
        onOpen3D: (): void => {
          this.showCaptureCenter = false;
          presenceReporter.setActivity('idle');
        }
      })
    } else {
    Scroll() {
      Column({ space: 12 }) {
        Row({ space: 8 }) {
          Text('← 返回采集中心').fontSize(12).fontColor(Theme.QUANTUM_BLUE)
            .padding({ left: 10, right: 10, top: 6, bottom: 6 })
            .backgroundColor(Theme.GLASS_STRONG).borderRadius(10)
            .onClick((): void => {
              this.showCaptureCenter = true;
              presenceReporter.setActivity('capturing');
            })
          Blank()
        }.width('100%')
        PageHeader({
          title: '端侧 3DGS 现场扫描',
          subtitle: '完全本地重建（SpatialReconKit + AR Engine），不依赖云服务'
        })

        if (!this.supported) {
          Text('当前设备不支持端侧 3D 重建（需要支持 AR Engine 的 HarmonyOS 6.1+ 设备）')
            .fontSize(12).fontColor(Theme.WARNING)
        } else {
          if (this.phase === 'idle') {
            Column({ space: 6 }) {
              // 关联案件选择统一使用公共 CasePicker，保留原自动识别/选中/手动输入逻辑
              CasePicker({
                title: '关联案件（自动识别）',
                caseId: this.pickedCaseId.length > 0 ? this.pickedCaseId : this.caseId,
                caseLabel: this.caseSelectedLabel(),
                cases: this.cases,
                casesNote: this.casesNote,
                casesLoading: this.casesLoading,
                onRefresh: (): void => { this.loadCases(); },
                onPick: (id: string): void => { this.pickCaseFromCapture(id); }
              })
              if (this.manualCase) {
                TextInput({ placeholder: '手动输入案件编号/ID', text: this.caseInput })
                  .onChange((v: string) => { this.caseInput = v; })
              } else {
                Text('案件不在列表？切换到手动输入')
                  .fontSize(10).fontColor(Theme.TEXT_TERTIARY).width('100%')
                  .onClick((): void => { this.manualCase = true; })
              }
            }
            .width('100%')
            Button(this.connText.length > 0 ? this.connText : '测试后端 8767 连接')
              .width('100%').height(34).type(ButtonType.Capsule)
              .backgroundColor(Theme.GLASS_STRONG).fontColor(Theme.TEXT_SECONDARY)
              .onClick(() => { this.testConnection(); })
            TextInput({ placeholder: '现场名称，例如 仓库现场', text: this.roomName })
              .onChange((v: string) => { this.roomName = v; })
            Button('开始扫描（绕现场缓慢移动）')
              .width('100%').height(46).type(ButtonType.Capsule)
              .backgroundColor(Theme.ACCENT_PURPLE).fontColor('#FFFFFF')
              .onClick(() => { this.startScan(); })
            if (this.scanHistory.length > 0) {
              Column({ space: 6 }) {
                Text(`历史扫描（${this.scanHistory.length}）· 点「查看」重新打开之前扫描的 3D 模型`)
                  .fontSize(11).fontColor(Theme.TEXT_SECONDARY).width('100%')
                ForEach(this.scanHistory.slice(0, 20), (rec: ScanRecord) => {
                  Row({ space: 6 }) {
                    Column({ space: 2 }) {
                      Text(rec.room).fontSize(12).fontColor(Theme.TEXT_PRIMARY).width('100%')
                      Text(`${this.fmtScanTime(rec.at)}${rec.caseLabel.length > 0 ? ' · ' + rec.caseLabel : (rec.caseId.length > 0 ? ' · ' + rec.caseId : '')}`)
                        .fontSize(9).fontColor(Theme.TEXT_TERTIARY).width('100%')
                    }.layoutWeight(1).alignItems(HorizontalAlign.Start)
                    Text('查看').fontSize(11).fontColor(Theme.QUANTUM_BLUE)
                      .padding({ left: 8, right: 8, top: 5, bottom: 5 })
                      .backgroundColor(Theme.GLASS_STRONG).borderRadius(8)
                      .onClick((): void => { this.openScanRecord(rec); })
                    Text('删除').fontSize(11).fontColor(Theme.ERROR)
                      .padding({ left: 8, right: 8, top: 5, bottom: 5 })
                      .backgroundColor('rgba(239,68,68,0.08)').borderRadius(8)
                      .onClick((): void => { this.removeScanRecord(rec.id); })
                  }.width('100%').padding(8)
                  .backgroundColor(Theme.GLASS_CARD).borderRadius(10)
                }, (rec: ScanRecord): string => rec.id)
              }.width('100%')
            }
          }
          if (this.phase === 'scanning') {
            Stack() {
              CameraPreviewCanvas({ active: true }).width('100%')
              // AR 准星（中心测距点）
              Column() {
                Text('+').fontSize(22).fontColor('rgba(255,255,255,0.9)')
              }
              .width(30).height(30).borderRadius(15).border({ width: 1, color: 'rgba(255,255,255,0.7)' })
              .justifyContent(FlexAlign.Center).alignItems(HorizontalAlign.Center)
              ScanHud({
                autoMeasure: this.autoMeasure,
                phase: this.phase,
                onMaxReached: (): void => { this.stopScan(); },
                onSizeTick: (): void => { this.sampleArCenter(); }
              })
              if (this.measureMode) {
                Column()
                  .width('100%').height('100%')
                  .backgroundColor('rgba(47,107,255,0.05)')
                  .onClick((e: ClickEvent) => {
                    const nx = e.x / Math.max(1, this.unitW);
                    const ny = e.y / Math.max(1, this.unitH);
                    if (this.placingId.length > 0) this.placePending(nx, ny);
                    else this.measureAt(nx, ny);
                  })
              }
            }
            .width('100%').aspectRatio(3 / 4)
            .onAreaChange((_o: Area, n: Area) => {
              const w = parseFloat(n.width.toString()); const h = parseFloat(n.height.toString());
              if (!isNaN(w) && w > 0) { this.unitW = w; this.unitH = h; }
            })
            Row({ space: 8 }) {
              Button(this.autoMeasure ? '自动测距：开' : '自动测距：关')
                .layoutWeight(1).height(34).type(ButtonType.Capsule)
                .backgroundColor(this.autoMeasure ? Theme.SUCCESS : Theme.GLASS_STRONG)
                .fontColor(this.autoMeasure ? '#FFFFFF' : Theme.TEXT_PRIMARY)
                .onClick(() => { this.autoMeasure = !this.autoMeasure; })
              Button(this.measureMode ? '两点测距开' : '两点测距关')
                .layoutWeight(1).height(34).type(ButtonType.Capsule)
                .backgroundColor(this.measureMode ? Theme.WARNING : Theme.GLASS_STRONG)
                .fontColor(this.measureMode ? '#FFFFFF' : Theme.TEXT_PRIMARY)
                .onClick(() => {
                  this.measureMode = !this.measureMode;
                  this.measurePoints = [];
                  this.measureText = this.measureMode ? '点选地面/墙面两点可叠加实测距离' : '';
                  if (!this.measureMode) this.liveDistance = '';
                })
              Button('清空')
                .height(34).type(ButtonType.Capsule)
                .backgroundColor(Theme.GLASS_STRONG).fontColor(Theme.TEXT_PRIMARY)
                .onClick(() => { this.measurePoints = []; this.measureText = ''; })
            }.width('100%')
            if (this.autoSizeNote.length > 0) {
              Text(this.autoSizeNote).fontSize(10).fontColor(Theme.SUCCESS).width('100%')
            }
            if (this.measureText.length > 0) Text(this.measureText).fontSize(11).fontColor(Theme.QUANTUM_BLUE)
            Button('停止采集并端侧重建')
              .width('100%').height(44).type(ButtonType.Capsule)
              .backgroundColor(Theme.ERROR).fontColor('#FFFFFF')
              .onClick(() => { this.stopScan(); })
          }
          if (this.phase === 'building') {
            Text(`端侧重建中 ${Math.round(this.progress * 100)}%`).fontSize(14).fontColor(Theme.QUANTUM_BLUE)
            Progress({ value: Math.round(this.progress * 100), total: 100, type: ProgressType.Linear }).width('100%')
          }
          if (this.phase === 'done' && this.modelPath.length > 0) {
            Text(this.notice).fontSize(12).fontColor(Theme.SUCCESS)
            if (this.autoSizeNote.length > 0) {
              Text(this.autoSizeNote).fontSize(10).fontColor(Theme.SUCCESS).width('100%')
            }
            Column({ space: 6 }) {
              Text('真实尺寸（AR 自动测算，可修正，单位米）').fontSize(11).fontColor(Theme.TEXT_SECONDARY)
              Row({ space: 6 }) {
                TextInput({ placeholder: '长', text: this.realLength }).type(InputType.Number).layoutWeight(1)
                  .onChange((v: string) => { this.realLength = v; })
                TextInput({ placeholder: '宽', text: this.realWidth }).type(InputType.Number).layoutWeight(1)
                  .onChange((v: string) => { this.realWidth = v; })
                TextInput({ placeholder: '高', text: this.realHeight }).type(InputType.Number).layoutWeight(1)
                  .onChange((v: string) => { this.realHeight = v; })
              }.width('100%')
              TextInput({ placeholder: '案发时间（如 2026-12-12 21:30）', text: this.incidentTime })
                .onChange((v: string) => { this.incidentTime = v; })
              Row({ space: 6 }) {
                TextInput({ placeholder: '环境（室内/室外/仓库）', text: this.envText }).layoutWeight(1)
                  .onChange((v: string) => { this.envText = v; })
                TextInput({ placeholder: '天气（晴/阴/雨/雪/雾）', text: this.weatherText }).layoutWeight(1)
                  .onChange((v: string) => { this.weatherText = v; })
              }.width('100%')
              Row({ space: 6 }) {
                Text('光照').fontSize(11).fontColor(Theme.TEXT_SECONDARY)
                Select([{ value: '日光' }, { value: '黄昏' }, { value: '夜间' }, { value: '人工照明' }, { value: '昏暗' }])
                  .selected(this.lightingText === '黄昏' ? 1 : (this.lightingText === '夜间' ? 2 : (this.lightingText === '人工照明' ? 3 : (this.lightingText === '昏暗' ? 4 : 0))))
                  .value(this.lightingText)
                  .font({ size: 12 }).layoutWeight(1)
                  .onSelect((index: number) => {
                    const opts: string[] = ['日光', '黄昏', '夜间', '人工照明', '昏暗'];
                    this.lightingText = opts[index];
                  })
              }.width('100%')
              Button('保存真实参数并应用到 3D 视图')
                .width('100%').height(38).type(ButtonType.Capsule)
                .backgroundColor(Theme.ACCENT_PURPLE).fontColor('#FFFFFF')
                .onClick(() => { this.saveModelParams(); })
              if (this.modelNote.length > 0) Text(this.modelNote).fontSize(10).fontColor(Theme.TEXT_TERTIARY)
            }.width('100%').padding(10).backgroundColor(Theme.GLASS_CARD).borderRadius(12)
            Row({ space: 8 }) {
              Button('去絮状物（保细节）')
                .layoutWeight(1).height(38).type(ButtonType.Capsule)
                .backgroundColor(Theme.GLASS_STRONG).fontColor(Theme.TEXT_PRIMARY)
                .onClick(() => { this.denoisePly(0.03); })
              Button('强力去絮')
                .layoutWeight(1).height(38).type(ButtonType.Capsule)
                .backgroundColor('rgba(239,68,68,0.10)').fontColor(Theme.ERROR)
                .onClick(() => { this.denoisePly(0.15); })
            }.width('100%')
            Button(this.showViewer ? '收起 3D 视图' : '查看 3D 视图（单指旋转/双指缩放）')
              .width('100%').height(44).type(ButtonType.Capsule)
              .backgroundColor(Theme.QUANTUM_BLUE).fontColor('#FFFFFF')
              .onClick(() => { this.showViewer = !this.showViewer; })
            if (this.showViewer) {
              this.ViewerOverlay()
              Row({ space: 8 }) {
                Button(this.annotateMode ? '退出点选' : '点选标注')
                  .layoutWeight(1).height(38).type(ButtonType.Capsule)
                  .backgroundColor(this.annotateMode ? Theme.WARNING : Theme.GLASS_STRONG)
                  .fontColor(this.annotateMode ? '#FFFFFF' : Theme.TEXT_PRIMARY)
                  .onClick(() => { this.annotateMode = !this.annotateMode; })
                Button(this.syncing ? '同步中…' : '同步到犀照')
                  .layoutWeight(1).height(38).type(ButtonType.Capsule)
                  .backgroundColor(Theme.ACCENT_PURPLE).fontColor('#FFFFFF')
                  .enabled(!this.syncing)
                  .onClick(() => { this.syncModel(); })
              }.width('100%')
              if (this.annotateMode) {
                TextInput({ placeholder: '标注标签，例如 血迹/足迹/刀具', text: this.annoLabel })
                  .onChange((v: string) => { this.annoLabel = v; })
                TextInput({ placeholder: '备注（可选）', text: this.annoNote })
                  .onChange((v: string) => { this.annoNote = v; })
                Button('保存标注到当前位置')
                  .width('100%').height(38).type(ButtonType.Capsule)
                  .backgroundColor(Theme.QUANTUM_BLUE).fontColor('#FFFFFF')
                  .onClick(() => { this.addAnnotation(); })
              }
              if (this.pendingAnnotations().length > 0) {
                Text(`待定位对象 ${this.pendingAnnotations().length}`).fontSize(11).fontColor(Theme.WARNING)
                ForEach(this.pendingAnnotations().slice(0, 12), (a: ScanAnnotation) => {
                  Text(`· ${a.label}（${a.kind}） 点此选中，再点 3D 视图落位`)
                    .fontSize(10).fontColor(Theme.TEXT_SECONDARY)
                    .width('100%').padding({ top: 3, bottom: 3 })
                    .onClick(() => {
                      this.placingId = a.id; this.placingLabel = a.label;
                      this.annotateMode = true;
                      this.syncNote = '请点击 3D 视图中的实际位置完成落位：' + a.label;
                    })
                }, (a: ScanAnnotation) => a.id)
              }
            }
            if (this.placedAnnotations().length > 0) {
              Text(`现场要素 ${this.placedAnnotations().length}（点选高亮并查看信息）`)
                .fontSize(11).fontColor(Theme.TEXT_SECONDARY)
              ForEach(this.placedAnnotations(), (a: ScanAnnotation) => {
                Row({ space: 6 }) {
                  Circle().width(8).height(8).fill(this.annoColor(a.kind))
                  Text(`${a.label.length > 0 ? a.label : a.kind}（${a.kind}）`)
                    .fontSize(11)
                    .fontColor(this.selectedAnnoId === a.id ? Theme.QUANTUM_BLUE : Theme.TEXT_PRIMARY)
                    .layoutWeight(1)
                }
                .width('100%').padding({ top: 3, bottom: 3 })
                .backgroundColor(this.selectedAnnoId === a.id ? 'rgba(47,107,255,0.08)' : Color.Transparent)
                .borderRadius(8)
                .onClick((): void => { this.selectedAnnoId = this.selectedAnnoId === a.id ? '' : a.id; })
              }, (a: ScanAnnotation) => a.id)
            }
            if (this.hasSel()) { this.SelectedInfo() }
            Column({ space: 6 }) {
              Text('证物库（单独扫描后保存，可关联到现场）').fontSize(11).fontColor(Theme.TEXT_SECONDARY)
              Row({ space: 6 }) {
                TextInput({ placeholder: '类别(证物/尸体/痕迹/细节)', text: this.itemKind })
                  .layoutWeight(1).height(36)
                  .onChange((v: string): void => { this.itemKind = v; })
                Button('存为证物条目').height(36).type(ButtonType.Capsule)
                  .backgroundColor(Theme.ACCENT_PURPLE).fontColor('#FFFFFF')
                  .onClick((): void => { this.saveAsItem(); })
              }.width('100%')
              if (this.items.length === 0) {
                Text('暂无。扫描完一件证物后点“存为证物条目”。').fontSize(10).fontColor(Theme.TEXT_TERTIARY)
              }
              ForEach(this.items, (it: SceneItem) => {
                Row({ space: 6 }) {
                  Circle().width(8).height(8).fill(this.annoColor(it.kind))
                  Text(`${it.label}（${it.kind}）`).fontSize(11).fontColor(Theme.TEXT_PRIMARY).layoutWeight(1)
                  Text(this.linkingItemId === it.id ? '落点中…' : '关联')
                    .fontSize(10).fontColor(Theme.QUANTUM_BLUE)
                    .onClick((): void => { this.linkItem(it.id); })
                  Text('查看').fontSize(10).fontColor(Theme.TEXT_SECONDARY)
                    .onClick((): void => { this.viewItem(it); })
                }.width('100%').padding({ top: 3, bottom: 3 })
              }, (it: SceneItem) => it.id)
              if (this.viewItemPath.length > 0) {
                Column({ space: 4 }) {
                  Row() {
                    Text(`证物模型：${this.viewItemLabel}`).fontSize(11).fontColor(Theme.TEXT_PRIMARY).layoutWeight(1)
                    Text('收起').fontSize(10).fontColor(Theme.TEXT_TERTIARY)
                      .onClick((): void => { this.viewItemPath = ''; })
                  }.width('100%')
                  ModelViewer({ modelsJson: JSON.stringify([{ path: this.viewItemPath, room: this.viewItemLabel }]), transformJson: '{}' })
                }.width('100%')
              }
            }.width('100%').padding(10).backgroundColor(Theme.GLASS_CARD).borderRadius(12)
            Button('重新扫描')
              .width('100%').height(38).type(ButtonType.Capsule)
              .backgroundColor(Theme.GLASS_STRONG).fontColor(Theme.TEXT_PRIMARY)
              .onClick(() => { this.phase = 'idle'; this.modelPath = ''; this.showViewer = false; })
          }
        }
        this.CoopSection()
        if (this.error.length > 0) Text(this.error).fontSize(11).fontColor(Theme.ERROR)
        if (this.syncNote.length > 0) Text(this.syncNote).fontSize(11).fontColor(Theme.TEXT_SECONDARY)
        if (this.queueAuthError) {
          Text('鉴权失败（HTTP 401）：请在「设置 → 同步与令牌（犀照）」核对桌面同步令牌')
            .fontSize(11).fontColor(Theme.WARNING)
        }
        if (this.queueSessionInvalid > 0) {
          Text(`协同会话已失效（${this.queueSessionInvalid} 条）：请在协同扫描中清除旧会话并重新加入，失效任务不会自动重试`)
            .fontSize(11).fontColor(Theme.WARNING)
        }
        if (this.queueCount > 0) {
          Text(`待同步 ${this.queueCount} 条${this.queueFailedCount > 0 ? `（需人工处理/会话失效 ${this.queueFailedCount} 条）` : ''}，其余联网自动重传`)
            .fontSize(11).fontColor(this.queueFailedCount > 0 ? Theme.WARNING : Theme.TEXT_SECONDARY)
        }
        ForEach(this.queueFailedTasks, (t: SyncTask) => {
          Column({ space: 4 }) {
            Text(`${t.status === 'session_invalid' ? '会话失效' : '需人工处理'}：${t.kind} · ${t.lastError.length > 0 ? t.lastError : '未知原因'}`)
              .fontSize(10).fontColor(Theme.ERROR)
              .width('100%').maxLines(3)
              .textOverflow({ overflow: TextOverflow.Ellipsis })
            Row({ space: 10 }) {
              Text('重试')
                .fontSize(10).fontColor(Theme.QUANTUM_BLUE)
                .padding({ left: 8, right: 8, top: 4, bottom: 4 })
                .backgroundColor(Theme.GLASS_STRONG).borderRadius(8)
                .onClick((): void => { this.retryQueueTask(t.id); })
              Text('删除')
                .fontSize(10).fontColor(Theme.ERROR)
                .padding({ left: 8, right: 8, top: 4, bottom: 4 })
                .backgroundColor('rgba(239,68,68,0.08)').borderRadius(8)
                .onClick((): void => { this.removeQueueTask(t.id); })
            }
          }
          .width('100%').padding(8)
          .backgroundColor('rgba(239,68,68,0.05)').borderRadius(8)
        }, (t: SyncTask): string => t.id)
        Text("标注坐标是当前视图的归一化位置，用于现场交流与证据提示；精确三维坐标需在模型工作站复核。")
          .fontSize(9).fontColor(Theme.TEXT_TERTIARY)
      }
      .padding(16).width('100%')
    }
    .width('100%').height('100%')
    .backgroundColor(Theme.BG_DEEP)
    }
  }
}
