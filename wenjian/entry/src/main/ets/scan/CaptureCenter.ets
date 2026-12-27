// 扫描页升级：现场采集中心（工具网格 + 当前案件 + 检查表 + 环境信息 + 待同步队列 + 最近采集）。
// 保留原 3DGS 扫描入口（工具网格第一项回调父页打开原扫描完整界面）。
import { common } from '@kit.AbilityKit';
import { scanBarcode, scanCore } from '@kit.ScanKit';
import { presenceReporter } from '../common/PresenceReporter';
import { stepReporter, refs1 } from '../common/StepReporter';
import { timeSync } from '../common/TimeSync';
import { Theme } from '../theme/Theme';
import { PageHeader } from '../components/PageHeader';
import { CasePicker } from '../components/CasePicker';
import { syncQueue, SyncTask } from '../data/SyncQueue';
import {
  CHECKLIST_DEFS,
  CaptureCaseOption,
  GpsInfo,
  OrientationInfo,
  RecentCapture,
  captureService
} from './CaptureService';
import {
  JoinCodeParse,
  PhotoTemplateDef,
  TemplateProgressRow,
  computeTemplateProgress,
  defaultPhotoTemplate,
  formatBytes,
  formatDateTime,
  nextMissingRow,
  parseJoinCode,
  templateAllDone,
  templateMissingText,
  templateProgressText
} from './CapturePure';
import { PhotoTool } from './PhotoTool';
import { MeasureTool } from './MeasureTool';
import { RecognizeTool } from './RecognizeTool';
import { DocBatchTool } from './DocBatchTool';
import { BarcodeTool } from './BarcodeTool';
import { VideoTool } from './VideoTool';
import { HandoverTool } from './HandoverTool';
import { PanoramaTool } from './PanoramaTool';
import { MicroTool } from './MicroTool';
import { AudioTool } from './AudioTool';
import { RecorderTool } from './RecorderTool';
import { SketchTool } from './SketchTool';
import { PortraitTool } from './PortraitTool';
import { LineupTool } from './LineupTool';
import { TaskCardTool } from './TaskCardTool';
import { taskCardStore } from './TaskCardStore';
import { sensorSnapshot, formatSensorSummary, SensorSnapshotData } from '../common/SensorSnapshot';
import {
  ScanJoinResult,
  ScanSessionRecord,
  ScanSessionStatus,
  scanSessionClient,
  scanSessionStore
} from './ScanSessionClient';

interface ToolDef {
  key: string;
  icon: string;
  name: string;
  desc: string;
  group: string;
}

interface ToolGroup {
  title: string;
  keys: string[];
}

interface ChecklistRow {
  key: string;
  label: string;
  target: number;
  captureType: string;
  checked: boolean;
  count: number;
  category: string;
  showTitle: boolean;
}

const TOOLS: ToolDef[] = [
  { key: 'scan3d', icon: '◈', name: '三维扫描', desc: '3DGS 端侧重建', group: '影像与三维' },
  { key: 'photo', icon: '◎', name: '现场照相', desc: '质量分析/水印', group: '影像与三维' },
  { key: 'video', icon: '▶', name: '视频采集', desc: '≤200MB/时长', group: '影像与三维' },
  { key: 'panorama', icon: '◫', name: '多角度照片', desc: '3-8张/桌面端拼接', group: '影像与三维' },
  { key: 'micro', icon: '✚', name: '物证微距', desc: '编号/比例尺/多角度', group: '影像与三维' },
  { key: 'doc', icon: '▤', name: '文档连拍', desc: '多页合并 PDF', group: '识别与文档' },
  { key: 'recognize', icon: '⌕', name: '证件/车牌/文书', desc: '视觉识别+校验', group: '识别与文档' },
  { key: 'barcode', icon: '▥', name: '条形码/证物标签', desc: '扫码/校验/封签核对', group: '识别与文档' },
  { key: 'sketch', icon: '✎', name: '手绘草图', desc: '画线/标注/测距', group: '笔录与测量' },
  { key: 'portrait', icon: '◉', name: '模拟画像', desc: '口述→照片级写实画像', group: '笔录与测量' },
  { key: 'measure', icon: '↔', name: '标尺测量', desc: '像素比例实测', group: '笔录与测量' },
  { key: 'handover', icon: '⇄', name: '证据交接', desc: '照片/编号/签收', group: '笔录与测量' },
  { key: 'lineup', icon: '▦', name: '辨认列队', desc: '人像采集记录', group: '笔录与测量' },
  { key: 'taskcard', icon: '▣', name: '任务卡', desc: '本地/桌面任务', group: '笔录与测量' },
  { key: 'audio', icon: '♪', name: '环境声', desc: '30s WAV/底噪', group: '录音与辅助' },
  { key: 'recorder', icon: '●', name: '执法记录仪', desc: '60s自动分段', group: '录音与辅助' },
  { key: 'checklist', icon: '☑', name: '现场检查表', desc: '采集进度', group: '录音与辅助' },
  { key: 'env', icon: '⌖', name: '环境信息', desc: 'GPS/朝向/传感器', group: '录音与辅助' }
];

const TOOL_GROUPS: ToolGroup[] = [
  { title: '影像与三维', keys: ['scan3d', 'photo', 'video', 'panorama', 'micro'] },
  { title: '识别与文档', keys: ['doc', 'recognize', 'barcode'] },
  { title: '笔录与测量', keys: ['sketch', 'portrait', 'measure', 'handover', 'lineup', 'taskcard'] },
  { title: '录音与辅助', keys: ['audio', 'recorder', 'checklist', 'env'] }
];

@Component
export struct CaptureCenter {
  @Prop @Watch('onCaseIdChanged') caseId: string = '';
  @Prop caseLabel: string = '';
  @Prop cases: CaptureCaseOption[] = [];
  @Prop casesNote: string = '';
  @Prop casesLoading: boolean = false;
  onRefreshCases: () => void = (): void => {};
  onPickCase: (id: string) => void = (_id: string): void => {};
  onOpen3D: () => void = (): void => {};

  @State private activeTool: string = 'home';
  /** 草图绘制中禁用外层滚动，非绘制区仍可滚动查看底部按钮 */
  @State private sketchDrawing: boolean = false;
  @State private deviceName: string = '';
  @State private recent: RecentCapture[] = [];
  @State private ckRows: ChecklistRow[] = [];
  @State private ckDone: number = 0;
  @State private ckTotal: number = 0;
  @State private ckPercent: number = 0;
  @State private ckAllDone: boolean = false;
  @State private queueCount: number = 0;
  @State private queueFailedCount: number = 0;
  @State private queueAuthError: boolean = false;
  @State private queueFailedTasks: SyncTask[] = [];
  @State private envTime: string = '';
  @State private envDevice: string = '';
  @State private envGps: string = '';
  @State private envLocStatus: string = '';
  @State private envOrient: string = '';
  @State private envOrientStatus: string = '';
  @State private envSensor: string = '';
  @State private envSensorTime: string = '';
  @State private envSensorFlags: string = '';
  @State private envBusy: boolean = false;
  @State private envTimeOffset: string = '';
  @State private envTimeOffsetLarge: boolean = false;
  @State private envTimeSyncing: boolean = false;
  // ===== 现场照相组照引导（模板 items 与 capture_type 计数共用检查表状态） =====
  @State private tplId: string = '';
  @State private tplName: string = '';
  @State private tplSource: string = '内置默认';
  @State private tplError: string = '';
  @State private tplNote: string = '';
  @State private tplRows: TemplateProgressRow[] = [];
  @State private tplProgress: string = '';
  @State private tplMissing: string = '';
  @State private tplNextHint: string = '';
  @State private tplAllDone: boolean = false;
  @State private tplBusy: boolean = false;
  @State private groupConfirmOpen: boolean = false;
  @State private groupDoneAt: number = 0;
  @State private groupNotice: string = '';
  // ===== 扫码加入协同会话 =====
  @State private coopCodeInput: string = '';
  @State private coopScanning: boolean = false;
  @State private coopJoining: boolean = false;
  @State private coopJoined: boolean = false;
  @State private coopSessionId: string = '';
  @State private coopSliceLabel: string = '';
  @State private coopParticipants: number = 0;
  @State private coopFragments: number = 0;
  @State private coopMergeStatus: string = '';
  @State private coopNote: string = '';
  @State private coopError: string = '';
  @State private coopStatusBusy: boolean = false;
  @State private coopClearConfirm: boolean = false;
  private coopToken: string = '';
  private ctxReady: boolean = false;
  private queueListener: () => void = (): void => {};
  private disposed: boolean = false;

  aboutToAppear(): void {
    this.disposed = false;
    this.deviceName = captureService.getDeviceModel();
    try {
      this.queueListener = (): void => { void this.refreshQueueCount(); };
      syncQueue.addListener(this.queueListener);
      void this.refreshQueueCount();
    } catch (e) { /* ignore */ }
    const ctx: common.UIAbilityContext = getContext(this) as common.UIAbilityContext;
    const boot = async (): Promise<void> => {
      try {
        await captureService.ensureInit(ctx);
        this.ctxReady = true;
      } catch (e) {
        console.error(`[CaptureCenter] init: ${JSON.stringify(e)}`);
      }
      if (this.disposed) {
        return;
      }
      this.deviceName = captureService.getDeviceModel();
      this.refreshLocal();
      this.refreshTimeOffsetUi();
      void this.syncTimeNow();
      // 非阻塞读取传感器快照，后续拍照/测量等 capture meta.environment.sensor 可附带
      try {
        void sensorSnapshot.refresh().then((d: SensorSnapshotData): void => {
          if (!this.disposed) {
            this.applySensorSnapshot(d);
          }
        });
      } catch (e) { /* 传感器不可用不影响采集 */ }
    };
    void boot();
    this.envTime = formatDateTime(timeSync.nowMs());
    this.envDevice = this.deviceName;
    this.refreshTimeOffsetUi();
    // 启动直接展示内置默认组照模板（不发起任何网络请求，不依赖桌面模板）
    try {
      this.applyTemplateResult(defaultPhotoTemplate(this.caseId), '内置默认', '');
    } catch (e) { /* ignore */ }
  }

  aboutToDisappear(): void {
    this.disposed = true;
    try {
      syncQueue.removeListener(this.queueListener);
    } catch (e) { /* ignore */ }
  }

  onCaseIdChanged(): void {
    this.refreshChecklist();
    this.groupConfirmOpen = false;
    this.groupNotice = '';
    // 仅本地刷新默认模板计数，不自动发起网络请求；桌面模板由用户点击“刷新模板”触发
    try {
      this.applyTemplateResult(defaultPhotoTemplate(this.caseId), '内置默认', '');
    } catch (e) { /* ignore */ }
  }

  private refreshLocal(): void {
    this.recent = captureService.getRecent();
    this.refreshChecklist();
    this.applyTaskPresence(this.activeTool === 'home' ? 'home' : this.activeTool);
    // 模板只在用户点击“刷新模板”或切换案件时懒加载，启动不自动拉取，避免离线/401 报错干扰 3D 扫描入口
  }

  /** Presence detail：附带当前案件任务卡摘要（计数/标题摘要，脱敏由 PresenceLogic 处理） */
  private applyTaskPresence(tool: string): void {
    try {
      const d: Record<string, Object> = taskCardStore.presenceDetail(this.caseId, Date.now());
      d['tool'] = tool;
      presenceReporter.setDetail(d);
    } catch (e) { /* ignore */ }
  }

  private applySensorSnapshot(d: SensorSnapshotData): void {
    this.envSensor = formatSensorSummary(d);
    this.envSensorTime = d.captured_at;
    const flags: string[] = [];
    flags.push(`方向:${d.orientation.available ? '可用' : '不可用'}`);
    flags.push(`环境光:${d.ambient_light_available ? '可用' : '不可用'}`);
    flags.push(`加速度计:${d.accelerometer_available ? '可用' : '不可用'}`);
    flags.push(`气压:${d.pressure_available ? '可用' : '不可用'}`);
    flags.push(`磁力计:${d.magnetic_field_available ? '可用' : '不可用'}`);
    this.envSensorFlags = flags.join(' · ');
  }

  private refreshChecklist(): void {
    try {
      const st = captureService.getChecklist(this.caseId);
      const rows: ChecklistRow[] = [];
      for (const cat of CHECKLIST_DEFS) {
        for (let i: number = 0; i < cat.items.length; i++) {
          const item = cat.items[i];
          rows.push({
            key: item.key,
            label: item.label,
            target: item.target,
            captureType: item.captureType,
            checked: st.checked[item.key] === true,
            count: st.counts[item.key] ?? 0,
            category: cat.title,
            showTitle: i === 0
          });
        }
      }
      this.ckRows = rows;
      const p = captureService.checklistProgress(this.caseId);
      this.ckDone = p.done;
      this.ckTotal = p.total;
      this.ckPercent = p.percent;
      this.ckAllDone = p.allDone;
    } catch (e) { /* ignore */ }
  }

  private async refreshQueueCount(): Promise<void> {
    try {
      const arr: SyncTask[] = await syncQueue.list();
      const failed: SyncTask[] = arr.filter((t: SyncTask): boolean =>
        t.status === 'failed_manual' || t.status === 'session_invalid');
      const auth: boolean = syncQueue.hasAuthError();
      if (!this.disposed) {
        if (this.queueCount !== arr.length) { this.queueCount = arr.length; }
        if (this.queueFailedCount !== failed.length) { this.queueFailedCount = failed.length; }
        if (this.queueAuthError !== auth) { this.queueAuthError = auth; }
        this.queueFailedTasks = failed;
      }
    } catch (e) { /* ignore */ }
  }

  private async retryQueueTask(id: string): Promise<void> {
    await syncQueue.retry(id);
    await this.refreshQueueCount();
  }

  private async removeQueueTask(id: string): Promise<void> {
    await syncQueue.remove(id);
    await this.refreshQueueCount();
  }

  private caseDisplayLabel(): string {
    if (this.caseId.length === 0) {
      return '请选择案件';
    }
    for (const c of this.cases) {
      if (c.id === this.caseId) {
        const no: string = c.caseNo.length > 0 ? c.caseNo + ' · ' : '';
        return `${no}${c.title.length > 0 ? c.title : c.id}`;
      }
    }
    return this.caseLabel.length > 0 ? this.caseLabel : this.caseId;
  }

  private track(feature: string, step: string, status: string, detail?: Record<string, Object>,
    refs?: Record<string, string>): void {
    try {
      stepReporter.step(feature, step, this.caseId, this.caseDisplayLabel(), status, detail, refs);
    } catch (e) {
      // 忽略
    }
  }

  private openTool(key: string): void {
    const dt: Record<string, Object> = {};
    dt['tool'] = key;
    this.track(key === 'scan3d' ? 'scan3d' : 'capture', 'tool_opened', 'ok', dt);
    if (key === 'scan3d') {
      this.onOpen3D();
      return;
    }
    this.activeTool = key;
    this.sketchDrawing = false;
    presenceReporter.setActivity('capturing');
    this.applyTaskPresence(key);
    if (key === 'checklist') {
      this.refreshChecklist();
    }
    if (key === 'env') {
      this.refreshEnv();
    }
  }

  private backHome(): void {
    this.track('capture', 'tool_closed', 'ok');
    this.activeTool = 'home';
    this.sketchDrawing = false;
    presenceReporter.setActivity('capturing');
    this.applyTaskPresence('home');
    this.refreshLocal();
  }

  private errMsg(e: Object): string {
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

  private async ensureCaptureReady(): Promise<boolean> {
    if (this.ctxReady) {
      return true;
    }
    try {
      const ctx: common.UIAbilityContext = getContext(this) as common.UIAbilityContext;
      await captureService.ensureInit(ctx);
      this.ctxReady = true;
      return true;
    } catch (e) {
      console.error(`[CaptureCenter] ensureReady: ${this.errMsg(e as Object)}`);
      return false;
    }
  }

  private refreshTimeOffsetUi(): void {
    this.envTimeOffset = timeSync.timeOffsetText();
    this.envTimeOffsetLarge = timeSync.isLargeOffset();
  }

  private async syncTimeNow(): Promise<void> {
    if (this.envTimeSyncing) {
      return;
    }
    this.envTimeSyncing = true;
    try {
      await timeSync.syncNow();
    } catch (e) { /* 失败已在 TimeSync 内部标记未同步 */ }
    this.envTimeSyncing = false;
    if (!this.disposed) {
      this.refreshTimeOffsetUi();
      this.envTime = formatDateTime(timeSync.nowMs());
    }
  }

  // ===== 组照模板引导 =====

  private async refreshTemplateCard(force: boolean): Promise<void> {
    if (this.tplBusy) {
      return;
    }
    this.tplBusy = true;
    this.track('capture', 'templates_refreshed', 'started');
    try {
      if (!(await this.ensureCaptureReady())) {
        this.tplBusy = false;
        return;
      }
      const res = await captureService.fetchTemplates(this.caseId, force);
      const tpl: PhotoTemplateDef = res.templates[0];
      this.applyTemplateResult(tpl, res.source, res.error);
      this.track('capture', 'templates_refreshed', res.error.length > 0 ? 'fallback' : 'ok');
    } catch (e) {
      this.applyTemplateResult(defaultPhotoTemplate(this.caseId), '内置默认（异常）', this.errMsg(e as Object));
      this.track('capture', 'templates_refreshed', 'failed');
    } finally {
      this.tplBusy = false;
    }
  }

  private applyTemplateResult(tpl: PhotoTemplateDef, source: string, error: string): void {
    const counts = captureService.captureTypeCounts(this.caseId);
    const rows: TemplateProgressRow[] = computeTemplateProgress(tpl, counts);
    this.tplId = tpl.id;
    this.tplName = tpl.name;
    const fallback: boolean = error.length > 0 || source.indexOf('桌面模板') < 0;
    this.tplSource = fallback ? (source.length > 0 ? source : '内置默认') : source;
    // 如实保留拉取失败原因，仅以一行小字提示，不弹窗打断采集
    this.tplError = error;
    this.tplNote = fallback
      ? (error.length > 0 ? `使用内置默认模板：${error}` : '使用内置默认模板（桌面无模板）')
      : '';
    this.tplRows = rows;
    this.tplProgress = templateProgressText(rows);
    this.tplMissing = templateMissingText(rows);
    this.tplAllDone = templateAllDone(rows);
    const next: TemplateProgressRow | null = nextMissingRow(rows);
    this.tplNextHint = next !== null
      ? `建议下一目标：${next.captureType}（还差 ${next.missing} 张）`
      : '组照目标已满足，可完成采集组';
    try {
      this.groupDoneAt = captureService.getGroupCompletedAt(this.caseId, tpl.id);
    } catch (e) {
      this.groupDoneAt = 0;
    }
  }

  private onCompleteGroupClick(): void {
    if (this.tplRows.length === 0) {
      return;
    }
    if (this.tplAllDone) {
      this.completeGroupNow(false);
    } else {
      this.groupConfirmOpen = true;
    }
  }

  private completeGroupNow(forced: boolean): void {
    const tid: string = this.tplId.length > 0 ? this.tplId : 'builtin_photo_group';
    const ts: number = captureService.recordGroupCompleted(this.caseId, tid);
    this.groupDoneAt = ts;
    this.groupConfirmOpen = false;
    const missTxt: string = templateMissingText(this.tplRows);
    this.groupNotice = forced
      ? `已记录组照完成（未满足目标：${missTxt}）`
      : '组照采集组已完成：已写入本地检查表完成记录并更新态势';
    try {
      const missingCount: number = this.tplRows.filter((r: TemplateProgressRow): boolean => !r.done).length;
      presenceReporter.setDetail({
        'tool': 'photo_group',
        'group_id': tid,
        'group_name': this.tplName,
        'group_complete': true,
        'group_forced': forced,
        'group_missing': missingCount,
        'group_progress': this.tplProgress
      });
      presenceReporter.setActivity('capturing');
    } catch (e) { /* ignore */ }
    this.refreshChecklist();
    const dc: Record<string, Object> = {};
    dc['groupId'] = tid;
    dc['groupName'] = this.tplName;
    dc['forced'] = forced;
    dc['missing'] = missTxt;
    this.track('capture', 'group_completed', forced ? 'forced' : 'ok', dc);
  }

  // ===== 扫码加入协同会话 =====

  private async scanJoinCoop(): Promise<void> {
    if (this.coopScanning || this.coopJoining) {
      return;
    }
    if (!(await this.ensureCaptureReady())) {
      this.coopError = '采集服务未初始化';
      return;
    }
    this.coopScanning = true;
    this.coopError = '';
    this.coopNote = '正在打开系统扫码…';
    try {
      const supported: boolean = scanCore.isDefaultScanSupported();
      if (!supported) {
        this.coopError = '当前设备不支持系统默认扫码（ScanKit），请手动输入加入码';
        this.coopNote = '';
        return;
      }
      const res: scanBarcode.ScanResult = await scanBarcode.startScanForResult(
        getContext(this) as common.UIAbilityContext,
        { scanTypes: [scanCore.ScanType.ALL], enableMultiMode: false, enableAlbum: true }
      );
      const val: string = (res.originalValue ?? '').trim();
      if (val.length === 0) {
        this.coopError = '扫码未返回内容';
        this.coopNote = '';
        return;
      }
      const parsed: JoinCodeParse = parseJoinCode(val);
      if (!parsed.valid) {
        const shown: string = val.length > 40 ? val.substring(0, 40) + '…' : val;
        this.coopError = `无法解析扫码内容（${shown}）：${parsed.error}`;
        this.coopNote = '';
        return;
      }
      this.coopCodeInput = parsed.code;
      this.coopScanning = false;
      await this.joinCoopByCode(parsed.code, parsed.source);
    } catch (e) {
      const msg: string = this.errMsg(e as Object);
      const cancel: boolean = msg.indexOf('cancel') >= 0 || msg.indexOf('1000500002') >= 0;
      this.coopError = cancel ? '已取消扫码' : `系统扫码失败：${msg}（可手动输入加入码）`;
      this.coopNote = '';
    } finally {
      this.coopScanning = false;
    }
  }

  private async joinCoopManual(): Promise<void> {
    const raw: string = this.coopCodeInput.trim();
    if (raw.length === 0) {
      this.coopError = '请输入协同会话加入码';
      this.coopNote = '';
      return;
    }
    const parsed: JoinCodeParse = parseJoinCode(raw);
    if (!parsed.valid) {
      this.coopError = parsed.error;
      this.coopNote = '';
      return;
    }
    this.coopCodeInput = parsed.code;
    await this.joinCoopByCode(parsed.code, parsed.source);
  }

  private async joinCoopByCode(code: string, source: string): Promise<void> {
    if (this.coopJoining) {
      return;
    }
    if (!(await this.ensureCaptureReady())) {
      this.coopError = '采集服务未初始化';
      return;
    }
    this.coopJoining = true;
    this.coopError = '';
    this.coopNote = `正在加入协同会话（加入码 ${code} · ${source}）…`;
    try {
      const devName: string = this.deviceName.trim().length > 0 ? this.deviceName.trim() : '鸿蒙勘查手机';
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
      this.coopJoined = true;
      this.coopSessionId = res.session_id;
      this.coopSliceLabel = res.slice_label;
      this.coopParticipants = 1;
      this.coopFragments = 0;
      this.coopMergeStatus = '';
      this.coopNote = `已加入协同会话：${res.session_id}（分区 ${res.slice_label.length > 0 ? res.slice_label : '-'}，参与人数 1）`;
      presenceReporter.setActivity('cooperate_scan');
      presenceReporter.setDetailCoop(1, 0, res.slice_label);
      const dj: Record<string, Object> = {};
      dj['slice'] = res.slice_label;
      dj['source'] = source;
      this.track('coop', 'joined', 'ok', dj, refs1('taskId', res.session_id));
      await this.refreshCoopStatus();
    } catch (e) {
      this.coopError = `加入协同会话失败：${this.errMsg(e as Object)}`;
      this.coopNote = '';
      this.track('coop', 'joined', 'failed');
    } finally {
      this.coopJoining = false;
    }
  }

  private clearCoopSession(): void {
    const sid: string = this.coopSessionId;
    // 同步清除持久化会话，避免进入 3D 扫描页时被 restoreCoopSession 恢复为已清除的旧会话
    if (sid.length > 0) {
      try { scanSessionStore.removeSession(sid); } catch (e) { /* ignore */ }
    }
    this.coopJoined = false;
    this.coopSessionId = '';
    this.coopSliceLabel = '';
    this.coopParticipants = 0;
    this.coopFragments = 0;
    this.coopMergeStatus = '';
    this.coopToken = '';
    this.coopClearConfirm = false;
    this.coopError = '';
    this.coopNote = `已清除本地协同会话${sid.length > 0 ? ' ' + sid : ''}（桌面会话记录保留）`;
    this.track('coop', 'cleared', 'ok', undefined, sid.length > 0 ? refs1('taskId', sid) : undefined);
  }

  private async refreshCoopStatus(): Promise<void> {
    if (this.coopStatusBusy || !this.coopJoined || this.coopSessionId.length === 0) {
      return;
    }
    let token: string = this.coopToken;
    if (token.length === 0) {
      const rec: ScanSessionRecord | null = scanSessionStore.getById(this.coopSessionId);
      if (rec !== null) {
        token = rec.device_token;
        this.coopToken = token;
      }
    }
    if (token.length === 0) {
      this.coopError = '本地缺少协同会话令牌，无法刷新状态';
      return;
    }
    this.coopStatusBusy = true;
    try {
      const st: ScanSessionStatus = await scanSessionClient.status(this.coopSessionId, token);
      this.coopParticipants = st.participantsCount;
      this.coopMergeStatus = st.merge_status;
      this.coopFragments = st.fragments.length;
      const sl: Object | undefined = st.session['slice_label'];
      if (typeof sl === 'string' && (sl as string).length > 0) {
        this.coopSliceLabel = sl as string;
      }
      this.coopNote = `协同会话 ${this.coopSessionId} · 分区 ${this.coopSliceLabel.length > 0 ? this.coopSliceLabel : '-'} · 参与人数 ${this.coopParticipants} · 片段 ${this.coopFragments}`;
      try {
        scanSessionStore.updateHeartbeat(this.coopSessionId, st.participantsCount, st.merge_status, []);
      } catch (pe) { /* ignore persist */ }
      presenceReporter.setDetailCoop(this.coopParticipants, st.fragments.length, this.coopSliceLabel);
    } catch (e) {
      this.coopError = `刷新协同状态失败：${this.errMsg(e as Object)}`;
    } finally {
      this.coopStatusBusy = false;
    }
  }

  private async refreshEnv(): Promise<void> {
    if (this.envBusy) {
      return;
    }
    this.envBusy = true;
    void this.syncTimeNow();
    this.envTime = formatDateTime(timeSync.nowMs());
    this.refreshTimeOffsetUi();
    this.envDevice = captureService.getDeviceModel();
    this.envGps = '正在定位…';
    this.envOrient = '正在读取方向传感器…';
    try {
      const gps: GpsInfo | null = await captureService.getLocation();
      if (gps !== null) {
        this.envGps = `${gps.lat.toFixed(6)}, ${gps.lng.toFixed(6)}（精度 ±${Math.round(gps.acc)}m）`;
      } else {
        this.envGps = '未获取到位置';
      }
      this.envLocStatus = captureService.getLocationStatus();
    } catch (e) {
      this.envGps = '定位异常';
      this.envLocStatus = '定位异常';
    }
    try {
      const ori: OrientationInfo | null = await captureService.getOrientation();
      if (ori !== null) {
        this.envOrient = `方位角 ${ori.azimuth.toFixed(1)}° · 俯仰 ${ori.pitch.toFixed(1)}° · 横滚 ${ori.roll.toFixed(1)}°`;
      } else {
        this.envOrient = '方向传感器不可用';
      }
      this.envOrientStatus = captureService.getOrientationStatus();
    } catch (e) {
      this.envOrient = '方向读取异常';
      this.envOrientStatus = '方向读取异常';
    }
    try {
      this.envSensor = '正在读取传感器快照…';
      const snap: SensorSnapshotData = await sensorSnapshot.refresh();
      this.applySensorSnapshot(snap);
    } catch (e) {
      this.envSensor = '传感器快照读取异常（不影响采集）';
      this.envSensorTime = '';
      this.envSensorFlags = '';
    }
    this.envBusy = false;
    const de: Record<string, Object> = {};
    de['hasGps'] = this.envGps.indexOf('±') >= 0;
    de['hasOrientation'] = this.envOrient.indexOf('方位角') >= 0;
    this.track('env', 'refreshed', 'ok', de);
  }

  private toggleRow(row: ChecklistRow): void {
    captureService.toggleChecklistItem(this.caseId, row.key);
    this.refreshChecklist();
    const dc: Record<string, Object> = {};
    dc['item'] = row.key;
    dc['wasChecked'] = row.checked;
    this.track('checklist', 'toggled', 'ok', dc);
  }

  private statusText(r: RecentCapture): string {
    if (r.status === 'synced') {
      return '已上传';
    }
    if (r.status === 'pending') {
      return '待同步';
    }
    if (r.status === 'failed_manual') {
      return '需人工处理';
    }
    return r.status;
  }

  private statusColor(r: RecentCapture): string {
    if (r.status === 'synced') {
      return Theme.SUCCESS;
    }
    if (r.status === 'pending') {
      return Theme.WARNING;
    }
    return Theme.ERROR;
  }

  private toolsOf(keys: string[]): ToolDef[] {
    const out: ToolDef[] = [];
    for (let i: number = 0; i < keys.length; i++) {
      for (let j: number = 0; j < TOOLS.length; j++) {
        if (TOOLS[j].key === keys[i]) {
          out.push(TOOLS[j]);
          break;
        }
      }
    }
    return out;
  }

  @Builder
  ToolCard(t: ToolDef) {
    Column({ space: 4 }) {
      Text(t.icon).fontSize(22).fontColor(t.key === 'scan3d' ? Theme.ACCENT_PURPLE : Theme.QUANTUM_BLUE)
      Text(t.name).fontSize(12).fontWeight(FontWeight.Medium).fontColor(Theme.TEXT_PRIMARY)
        .maxLines(1).textOverflow({ overflow: TextOverflow.Ellipsis })
      Text(t.desc).fontSize(9).fontColor(Theme.TEXT_TERTIARY)
        .maxLines(1).textOverflow({ overflow: TextOverflow.Ellipsis })
    }
    .width('31.5%')
    .height(84)
    .justifyContent(FlexAlign.Center)
    .padding({ left: 4, right: 4 })
    .margin({ bottom: 8 })
    .backgroundColor(Theme.GLASS_STRONG)
    .borderRadius(14)
    .border({ width: 1, color: Theme.GLASS_BORDER })
    .accessibilityText(`${t.name}：${t.desc}`)
    .onClick((): void => { this.openTool(t.key); })
  }

  @Builder
  HomeView() {
    Column({ space: 12 }) {
      Column() {
        PageHeader({
          title: '现场采集中心',
          subtitle: '真实相机/相册采集 · 端侧质控 · 回传桌面犀照（3DGS 扫描保留）'
        })
      }.width('100%').alignItems(HorizontalAlign.Start)

      // 当前案件选择统一使用公共 CasePicker，保留原有步骤上报行为
      CasePicker({
        title: '当前案件',
        caseId: this.caseId,
        caseLabel: this.caseLabel,
        cases: this.cases,
        casesNote: this.casesNote,
        casesLoading: this.casesLoading,
        onRefresh: (): void => {
          this.track('capture', 'cases_refreshed', 'started');
          this.onRefreshCases();
        },
        onPick: (id: string): void => {
          this.onPickCase(id);
          const dp: Record<string, Object> = {};
          dp['caseId'] = id;
          this.track('capture', 'case_picked', 'ok', dp);
        }
      })

      // 现场照相组照引导（模板 items 与 capture_type 计数共用检查表状态）
      Column({ space: 6 }) {
        Row({ space: 8 }) {
          Text('现场照相组照引导').fontSize(12).fontWeight(FontWeight.Medium).fontColor(Theme.TEXT_PRIMARY).layoutWeight(1)
          Text(this.tplBusy ? '刷新中…' : '刷新模板').fontSize(11).fontColor(Theme.QUANTUM_BLUE)
            .onClick((): void => { if (!this.tplBusy) { void this.refreshTemplateCard(true); } })
        }.width('100%')
        Text(`${this.tplName.length > 0 ? this.tplName : '现场照相组照'} · ${this.tplSource} · 计数范围：本机`)
          .fontSize(10).fontColor(Theme.TEXT_TERTIARY).width('100%')
        if (this.tplNote.length > 0) {
          Text(this.tplNote).fontSize(9).fontColor(Theme.TEXT_TERTIARY).width('100%')
        }
        if (this.tplError.length > 0) {
          // 保留字段兼容，但绝不把模板网络失败当作错误显示
          Text('内置默认模板已加载').fontSize(9).fontColor(Theme.TEXT_TERTIARY).width('100%')
        }
        if (this.tplRows.length === 0) {
          Text('暂无组照模板，点击“刷新模板”加载').fontSize(10).fontColor(Theme.TEXT_TERTIARY).width('100%')
        }
        ForEach(this.tplRows, (r: TemplateProgressRow) => {
          Row({ space: 6 }) {
            Text(r.done ? '✓' : '○').fontSize(13).fontColor(r.done ? Theme.SUCCESS : Theme.TEXT_TERTIARY)
            Column({ space: 1 }) {
              Text(`${r.name} ${r.count}/${r.target}${r.done ? ' 已完成' : `（缺 ${r.missing} 张）`}`)
                .fontSize(11).fontColor(r.done ? Theme.SUCCESS : Theme.TEXT_PRIMARY).width('100%')
              if (r.hint.length > 0) {
                Text(r.hint).fontSize(9).fontColor(Theme.TEXT_TERTIARY).width('100%')
                  .maxLines(1).textOverflow({ overflow: TextOverflow.Ellipsis })
              }
            }.layoutWeight(1)
          }.width('100%').padding({ top: 2, bottom: 2 })
        }, (r: TemplateProgressRow, idx: number): string => `${r.key}_${idx}_${r.count}_${r.target}_${r.done}`)
        Text(this.tplNextHint).fontSize(10).fontColor(Theme.QUANTUM_BLUE).width('100%')
        if (this.groupDoneAt > 0) {
          Text(`组照完成记录：${formatDateTime(this.groupDoneAt)}`).fontSize(10).fontColor(Theme.SUCCESS).width('100%')
        }
        if (this.groupNotice.length > 0) {
          Text(this.groupNotice).fontSize(10).fontColor(Theme.TEXT_SECONDARY).width('100%')
        }
        if (this.groupConfirmOpen) {
          Column({ space: 6 }) {
            Text(`未满足组照目标：${this.tplMissing}`).fontSize(11).fontColor(Theme.WARNING).width('100%')
            Text('可选择“返回补拍”继续拍摄，或“仍然完成”记录本次组照完成（将标注缺项）。')
              .fontSize(10).fontColor(Theme.TEXT_SECONDARY).width('100%')
            Row({ space: 8 }) {
              Button('返回补拍').layoutWeight(1).height(36).type(ButtonType.Capsule)
                .backgroundColor(Theme.GLASS_STRONG).fontColor(Theme.TEXT_PRIMARY).fontSize(11)
                .onClick((): void => {
                  this.groupConfirmOpen = false;
                  this.openTool('photo');
                })
              Button('仍然完成').layoutWeight(1).height(36).type(ButtonType.Capsule)
                .backgroundColor(Theme.WARNING).fontColor('#FFFFFF').fontSize(11)
                .onClick((): void => { this.completeGroupNow(true); })
            }.width('100%')
          }
          .width('100%').padding(8).backgroundColor('rgba(245,158,11,0.10)').borderRadius(10)
        } else {
          Button(this.tplAllDone ? '完成采集组' : '完成采集组（未满足将提示缺项）')
            .width('100%').height(38).type(ButtonType.Capsule)
            .backgroundColor(this.tplAllDone ? Theme.SUCCESS : Theme.QUANTUM_BLUE).fontColor('#FFFFFF').fontSize(12)
            .enabled(this.tplRows.length > 0 && !this.tplBusy)
            .onClick((): void => { this.onCompleteGroupClick(); })
        }
      }
      .width('100%').padding(10).backgroundColor(Theme.GLASS_CARD).borderRadius(14)
      .border({ width: 1, color: Theme.GLASS_BORDER })

      Column({ space: 8 }) {
        ForEach(TOOL_GROUPS, (g: ToolGroup) => {
          Column({ space: 4 }) {
            Text(g.title).fontSize(11).fontWeight(FontWeight.Medium).fontColor(Theme.TEXT_SECONDARY)
              .width('100%')
            Flex({ wrap: FlexWrap.Wrap, justifyContent: FlexAlign.SpaceBetween }) {
              ForEach(this.toolsOf(g.keys), (t: ToolDef) => {
                this.ToolCard(t)
              }, (t: ToolDef) => t.key)
            }.width('100%')
          }.width('100%')
        }, (g: ToolGroup) => g.title)
      }.width('100%')

      // 检查表进度概览
      Column({ space: 6 }) {
        Row({ space: 8 }) {
          Text('现场检查表进度').fontSize(12).fontWeight(FontWeight.Medium).fontColor(Theme.TEXT_PRIMARY).layoutWeight(1)
          Text(`${this.ckDone}/${this.ckTotal}（${this.ckPercent}%）`).fontSize(11).fontColor(Theme.QUANTUM_BLUE)
        }.width('100%')
        Progress({ value: this.ckPercent, total: 100, type: ProgressType.Linear }).width('100%')
        if (this.ckAllDone) {
          Text('✓ 检查表全部完成，可结束采集').fontSize(11).fontColor(Theme.SUCCESS).width('100%')
        } else {
          Text('点“现场检查表”查看清单，拍照上传会自动累加对应项').fontSize(10).fontColor(Theme.TEXT_TERTIARY).width('100%')
          .onClick((): void => { this.openTool('checklist'); })
        }
      }
      .width('100%').padding(10).backgroundColor(Theme.GLASS_CARD).borderRadius(14)
      .border({ width: 1, color: Theme.GLASS_BORDER })

      // 协同扫描：扫码加入协同会话（ScanKit 真实扫码 + 解析加入码）或手动输入
      Column({ space: 6 }) {
        Text('协同扫描会话').fontSize(12).fontWeight(FontWeight.Medium).fontColor(Theme.TEXT_PRIMARY).width('100%')
        Row({ space: 8 }) {
          Button(this.coopScanning ? '扫码中…' : '扫码加入协同会话').layoutWeight(1).height(38).type(ButtonType.Capsule)
            .backgroundColor(Theme.ACCENT_PURPLE).fontColor('#FFFFFF').fontSize(12)
            .enabled(!this.coopScanning && !this.coopJoining)
            .onClick((): void => { void this.scanJoinCoop(); })
          Button(this.coopJoining ? '加入中…' : '手动加入').layoutWeight(1).height(38).type(ButtonType.Capsule)
            .backgroundColor(Theme.GLASS_STRONG).fontColor(Theme.TEXT_PRIMARY).fontSize(12)
            .enabled(!this.coopScanning && !this.coopJoining)
            .onClick((): void => { void this.joinCoopManual(); })
        }.width('100%')
        TextInput({ placeholder: '手动输入 6 位加入码或 xizhao://scan/join?code=XXXXXX', text: this.coopCodeInput })
          .onChange((v: string): void => { this.coopCodeInput = v; })
        if (this.coopJoined) {
          Column({ space: 2 }) {
            Text(`已加入会话：${this.coopSessionId}`).fontSize(11).fontColor(Theme.SUCCESS).width('100%')
              .maxLines(2).textOverflow({ overflow: TextOverflow.Ellipsis })
            Text(`分区：${this.coopSliceLabel.length > 0 ? this.coopSliceLabel : '-'} · 参与人数：${this.coopParticipants} · 片段：${this.coopFragments}${this.coopMergeStatus.length > 0 ? ' · 合并状态：' + this.coopMergeStatus : ''}`)
              .fontSize(10).fontColor(Theme.TEXT_SECONDARY).width('100%')
            Text(this.coopStatusBusy ? '刷新中…' : '刷新会话状态').fontSize(10).fontColor(Theme.QUANTUM_BLUE)
              .onClick((): void => { if (!this.coopStatusBusy) { void this.refreshCoopStatus(); } })
            Row({ space: 8 }) {
              if (!this.coopClearConfirm) {
                Text('清除本地会话').fontSize(11).fontColor(Theme.ERROR)
                  .height(44).padding({ left: 8, right: 8 }).textAlign(TextAlign.Center)
                  .accessibilityText('清除本地协同会话')
                  .onClick((): void => { this.coopClearConfirm = true; })
              } else {
                Text('确认清除？').fontSize(11).fontColor(Theme.WARNING)
                Text('取消').fontSize(11).fontColor(Theme.TEXT_SECONDARY)
                  .height(44).padding({ left: 8, right: 8 }).textAlign(TextAlign.Center)
                  .onClick((): void => { this.coopClearConfirm = false; })
                Text('确认清除').fontSize(11).fontColor(Theme.ERROR)
                  .height(44).padding({ left: 8, right: 8 }).textAlign(TextAlign.Center)
                  .accessibilityText('确认清除本地协同会话')
                  .onClick((): void => { this.clearCoopSession(); })
              }
            }.width('100%')
          }
          .width('100%').padding(8).backgroundColor('rgba(16,185,129,0.08)').borderRadius(8)
        }
        if (this.coopNote.length > 0) {
          Text(this.coopNote).fontSize(10).fontColor(Theme.TEXT_SECONDARY).width('100%')
        }
        if (this.coopError.length > 0) {
          Text(this.coopError).fontSize(10).fontColor(Theme.ERROR).width('100%')
        }
        Text('支持扫码解析：纯 6 位加入码 / xizhao://scan/join?code=XXXXXX / xizhao-scan:XXXXXX（大小写不敏感）')
          .fontSize(9).fontColor(Theme.TEXT_TERTIARY).width('100%')
      }
      .width('100%').padding(10).backgroundColor(Theme.GLASS_CARD).borderRadius(14)
      .border({ width: 1, color: Theme.GLASS_BORDER })

      // 最近采集（本地持久化）
      Column({ space: 6 }) {
        Row({ space: 8 }) {
          Text('最近采集').fontSize(12).fontWeight(FontWeight.Medium).fontColor(Theme.TEXT_PRIMARY).layoutWeight(1)
          Text('刷新').fontSize(11).fontColor(Theme.QUANTUM_BLUE)
            .onClick((): void => { this.refreshLocal(); })
        }.width('100%')
        if (this.recent.length === 0) {
          Text('暂无采集记录').fontSize(10).fontColor(Theme.TEXT_TERTIARY).width('100%')
        } else {
          ForEach(this.recent.slice(0, 12), (r: RecentCapture) => {
            Row({ space: 6 }) {
              Text(r.kind).fontSize(9).fontColor('#FFFFFF')
                .backgroundColor(Theme.QUANTUM_BLUE).borderRadius(6)
                .padding({ left: 6, right: 6, top: 2, bottom: 2 })
              Column({ space: 1 }) {
                Text(`${r.title}${r.captureType.length > 0 ? ' · ' + r.captureType : ''}`)
                  .fontSize(11).fontColor(Theme.TEXT_PRIMARY).width('100%')
                  .maxLines(1).textOverflow({ overflow: TextOverflow.Ellipsis })
                Text(`${formatDateTime(r.at)} · ${formatBytes(r.size)}${r.code.length > 0 ? ' · ' + r.code : ''}${r.evidenceId.length > 0 ? ' · 证物 ' + r.evidenceId : ''}`)
                  .fontSize(9).fontColor(Theme.TEXT_TERTIARY).width('100%')
                  .maxLines(1).textOverflow({ overflow: TextOverflow.Ellipsis })
              }.layoutWeight(1)
              Text(this.statusText(r)).fontSize(10).fontColor(this.statusColor(r))
            }
            .width('100%').padding({ top: 4, bottom: 4 })
          }, (r: RecentCapture, idx: number): string => `${r.id}_${r.status}_${idx}`)
        }
      }
      .width('100%').padding(10).backgroundColor(Theme.GLASS_CARD).borderRadius(14)
      .border({ width: 1, color: Theme.GLASS_BORDER })

      // 待同步队列（与 Scan3DPage 原有队列 UI 一致）
      Column({ space: 6 }) {
        Text(`待同步队列：${this.queueCount} 条${this.queueFailedCount > 0 ? `（需人工处理 ${this.queueFailedCount} 条）` : ''}`)
          .fontSize(11).fontColor(this.queueCount > 0 ? Theme.WARNING : Theme.TEXT_SECONDARY).width('100%')
        if (this.queueAuthError) {
          Text('鉴权失败（HTTP 401）：请在 闻简→设置/闻简页填写桌面同步令牌').fontSize(11).fontColor(Theme.WARNING).width('100%')
        }
        if (this.queueCount > 0 && this.queueFailedCount === 0) {
          Text('其余任务联网后自动重传（含采集 capture、扫描片段等）').fontSize(10).fontColor(Theme.TEXT_TERTIARY).width('100%')
        }
        ForEach(this.queueFailedTasks, (t: SyncTask) => {
          Column({ space: 4 }) {
            Text(`${t.status === 'session_invalid' ? '会话失效' : '需人工处理'}：${t.kind} · ${t.lastError.length > 0 ? t.lastError : '未知原因'}`)
              .fontSize(10).fontColor(Theme.ERROR).width('100%').maxLines(3)
              .textOverflow({ overflow: TextOverflow.Ellipsis })
            Row({ space: 10 }) {
              Text('重试').fontSize(10).fontColor(Theme.QUANTUM_BLUE)
                .padding({ left: 8, right: 8, top: 4, bottom: 4 })
                .backgroundColor(Theme.GLASS_STRONG).borderRadius(8)
                .onClick((): void => { void this.retryQueueTask(t.id); })
              Text('删除').fontSize(10).fontColor(Theme.ERROR)
                .padding({ left: 8, right: 8, top: 4, bottom: 4 })
                .backgroundColor('rgba(239,68,68,0.08)').borderRadius(8)
                .onClick((): void => { void this.removeQueueTask(t.id); })
            }
          }
          .width('100%').padding(8)
          .backgroundColor('rgba(239,68,68,0.05)').borderRadius(8)
        }, (t: SyncTask): string => t.id)
      }
      .width('100%').padding(10).backgroundColor(Theme.GLASS_CARD).borderRadius(14)
      .border({ width: 1, color: Theme.GLASS_BORDER })

      Text('采集数据仅存储在本机沙箱并回传已配置的犀照桌面端；定位/方向不可用时不影响采集。')
        .fontSize(9).fontColor(Theme.TEXT_TERTIARY).width('100%')
    }
    .width('100%')
  }

  @Builder
  ChecklistView() {
    Column({ space: 10 }) {
      Row({ space: 8 }) {
        Text('现场检查表').fontSize(18).fontWeight(FontWeight.Bold).fontColor(Theme.TEXT_PRIMARY).layoutWeight(1)
        Text('返回采集中心').fontSize(11).fontColor(Theme.QUANTUM_BLUE).onClick((): void => { this.backHome(); })
      }.width('100%')
      Text(this.caseId.length > 0 ? `关联案件：${this.caseLabel.length > 0 ? this.caseLabel : this.caseId}` : '未选择案件：检查表按 _default 保存，建议先选择案件')
        .fontSize(11).fontColor(this.caseId.length > 0 ? Theme.TEXT_SECONDARY : Theme.WARNING).width('100%')

      Column({ space: 6 }) {
        Row({ space: 8 }) {
          Text(`完成进度 ${this.ckDone}/${this.ckTotal}`).fontSize(12).fontWeight(FontWeight.Medium).fontColor(Theme.TEXT_PRIMARY).layoutWeight(1)
          Text(`${this.ckPercent}%`).fontSize(12).fontColor(Theme.QUANTUM_BLUE)
        }.width('100%')
        Progress({ value: this.ckPercent, total: 100, type: ProgressType.Linear }).width('100%')
        if (this.ckAllDone) {
          Text('✓ 全部完成，可结束采集').fontSize(12).fontWeight(FontWeight.Medium).fontColor(Theme.SUCCESS).width('100%')
        }
      }.width('100%').padding(10).backgroundColor(Theme.GLASS_CARD).borderRadius(12)

      Column({ space: 4 }) {
        ForEach(this.ckRows, (row: ChecklistRow) => {
          Column({ space: 4 }) {
            if (row.showTitle) {
              Text(row.category).fontSize(12).fontWeight(FontWeight.Bold).fontColor(Theme.TEXT_PRIMARY).width('100%')
                .margin({ top: 4 })
            }
            Row({ space: 8 }) {
              Text(row.checked ? '☑' : '☐').fontSize(18)
                .fontColor(row.checked ? Theme.SUCCESS : Theme.TEXT_TERTIARY)
              Column({ space: 1 }) {
                Text(row.label).fontSize(12)
                  .fontColor(row.checked ? Theme.SUCCESS : Theme.TEXT_PRIMARY)
                  .width('100%')
                if (row.captureType.length > 0) {
                  Text(`已采集 ${row.count}/${row.target} 张（${row.captureType}，上传后自动累加并勾选）`)
                    .fontSize(9).fontColor(Theme.TEXT_TERTIARY).width('100%')
                } else {
                  Text('手动勾选确认').fontSize(9).fontColor(Theme.TEXT_TERTIARY).width('100%')
                }
              }.layoutWeight(1)
            }
            .width('100%')
            .padding({ top: 4, bottom: 4 })
            .onClick((): void => { this.toggleRow(row); })
          }.width('100%')
        }, (row: ChecklistRow): string => `${row.key}_${row.checked}_${row.count}`)
      }
      .width('100%').padding(10).backgroundColor(Theme.GLASS_CARD).borderRadius(12)
      .border({ width: 1, color: Theme.GLASS_BORDER })

      Text('说明：现场照相各项在“现场照相”模块上传对应类别后自动累加计数，达到目标张数自动勾选；物证提取与文档项可手动勾选。')
        .fontSize(10).fontColor(Theme.TEXT_TERTIARY).width('100%')
    }
    .width('100%')
  }

  @Builder
  EnvView() {
    Column({ space: 10 }) {
      Row({ space: 8 }) {
        Text('环境信息').fontSize(18).fontWeight(FontWeight.Bold).fontColor(Theme.TEXT_PRIMARY).layoutWeight(1)
        Text('返回采集中心').fontSize(11).fontColor(Theme.QUANTUM_BLUE).onClick((): void => { this.backHome(); })
      }.width('100%')
      Column({ space: 8 }) {
        Text(`时间：${this.envTime}`).fontSize(12).fontColor(Theme.TEXT_PRIMARY).width('100%')
        Text(`时间偏差：${this.envTimeOffset.length > 0 ? this.envTimeOffset : timeSync.timeOffsetText()}${this.envTimeSyncing ? ' · 同步中…' : ''}`)
          .fontSize(12).fontColor(this.envTimeOffsetLarge ? Theme.WARNING : Theme.TEXT_PRIMARY).width('100%')
        if (this.envTimeOffsetLarge) {
          Text('⚠ 本机与服务器时间偏差超过 2000 ms，建议检查设备时间；仍可正常采集（元数据会记录 time_offset_ms）。')
            .fontSize(11).fontColor(Theme.WARNING).width('100%')
        }
        Text(`设备：${this.envDevice.length > 0 ? this.envDevice : this.deviceName}`).fontSize(12).fontColor(Theme.TEXT_PRIMARY).width('100%')
        Text(`GPS/经纬度：${this.envGps.length > 0 ? this.envGps : '未读取（点击刷新，需授权位置权限）'}`)
          .fontSize(12).fontColor(Theme.TEXT_PRIMARY).width('100%')
        Text(`位置权限/状态：${this.envLocStatus.length > 0 ? this.envLocStatus : captureService.getLocationStatus()}`)
          .fontSize(11).fontColor(Theme.TEXT_SECONDARY).width('100%')
        Text(`朝向/方位：${this.envOrient.length > 0 ? this.envOrient : '未读取（点击刷新）'}`)
          .fontSize(12).fontColor(Theme.TEXT_PRIMARY).width('100%')
        Text(`方向传感器状态：${this.envOrientStatus.length > 0 ? this.envOrientStatus : captureService.getOrientationStatus()}`)
          .fontSize(11).fontColor(Theme.TEXT_SECONDARY).width('100%')
        Text(`传感器快照：${this.envSensor.length > 0 ? this.envSensor : '未读取（点击刷新）'}`)
          .fontSize(12).fontColor(Theme.TEXT_PRIMARY).width('100%')
        Text(`传感器可用性（缺失标记 available:false）：${this.envSensorFlags.length > 0 ? this.envSensorFlags : '未探测'}`)
          .fontSize(10).fontColor(Theme.TEXT_SECONDARY).width('100%')
        if (this.envSensorTime.length > 0) {
          Text(`传感器记录时间：${this.envSensorTime}（拍照/测量等 capture 的 meta.environment.sensor 附带）`)
            .fontSize(10).fontColor(Theme.TEXT_SECONDARY).width('100%')
        }
      }
      .width('100%').padding(12).backgroundColor(Theme.GLASS_CARD).borderRadius(12)
      .border({ width: 1, color: Theme.GLASS_BORDER })

      Button(this.envBusy ? '读取中…' : '刷新环境信息（时间/设备/GPS/朝向/传感器）')
        .width('100%').height(42).type(ButtonType.Capsule)
        .backgroundColor(Theme.QUANTUM_BLUE).fontColor('#FFFFFF')
        .enabled(!this.envBusy)
        .onClick((): void => { void this.refreshEnv(); })

      if (this.envLocStatus.length > 0 && this.envLocStatus.indexOf('未授权') >= 0) {
        Text('位置未授权：采集仍可正常进行，照片/测量元数据中不包含 GPS。可到系统设置为本应用开启位置权限后重试。')
          .fontSize(10).fontColor(Theme.WARNING).width('100%')
      }
      Text('时间/设备来自系统；GPS 来自 LocationKit（首次请求会弹权限）；方位/环境光/倾角/气压/磁力来自 SensorServiceKit（逐项探测，缺失标记 available:false 不报错）。')
        .fontSize(10).fontColor(Theme.TEXT_TERTIARY).width('100%')
    }
    .width('100%')
  }

  build() {
    Scroll() {
      Column() {
        if (this.activeTool === 'photo') {
          PhotoTool({
            caseId: this.caseId, caseLabel: this.caseLabel, deviceName: this.deviceName,
            onDone: (): void => { this.backHome(); }
          })
        } else if (this.activeTool === 'measure') {
          MeasureTool({
            caseId: this.caseId, caseLabel: this.caseLabel, deviceName: this.deviceName,
            onDone: (): void => { this.backHome(); }
          })
        } else if (this.activeTool === 'recognize') {
          RecognizeTool({
            caseId: this.caseId, caseLabel: this.caseLabel, deviceName: this.deviceName,
            onDone: (): void => { this.backHome(); }
          })
        } else if (this.activeTool === 'doc') {
          DocBatchTool({
            caseId: this.caseId, caseLabel: this.caseLabel, deviceName: this.deviceName,
            onDone: (): void => { this.backHome(); }
          })
        } else if (this.activeTool === 'barcode') {
          BarcodeTool({
            caseId: this.caseId, caseLabel: this.caseLabel, deviceName: this.deviceName,
            onDone: (): void => { this.backHome(); }
          })
        } else if (this.activeTool === 'handover') {
          HandoverTool({
            caseId: this.caseId, caseLabel: this.caseLabel, deviceName: this.deviceName,
            onDone: (): void => { this.backHome(); }
          })
        } else if (this.activeTool === 'video') {
          VideoTool({
            caseId: this.caseId, caseLabel: this.caseLabel, deviceName: this.deviceName,
            onDone: (): void => { this.backHome(); }
          })
        } else if (this.activeTool === 'panorama') {
          PanoramaTool({
            caseId: this.caseId, caseLabel: this.caseLabel, deviceName: this.deviceName,
            onDone: (): void => { this.backHome(); }
          })
        } else if (this.activeTool === 'micro') {
          MicroTool({
            caseId: this.caseId, caseLabel: this.caseLabel, deviceName: this.deviceName,
            onDone: (): void => { this.backHome(); }
          })
        } else if (this.activeTool === 'audio') {
          AudioTool({
            caseId: this.caseId, caseLabel: this.caseLabel, deviceName: this.deviceName,
            onDone: (): void => { this.backHome(); },
            onSwitchMode: (): void => { this.openTool('recorder'); }
          })
        } else if (this.activeTool === 'recorder') {
          RecorderTool({
            caseId: this.caseId, caseLabel: this.caseLabel, deviceName: this.deviceName,
            onDone: (): void => { this.backHome(); },
            onSwitchMode: (): void => { this.openTool('audio'); }
          })
        } else if (this.activeTool === 'sketch') {
          SketchTool({
            caseId: this.caseId, caseLabel: this.caseLabel, deviceName: this.deviceName,
            onDone: (): void => { this.backHome(); },
            onDrawStateChange: (drawing: boolean): void => { this.sketchDrawing = drawing; }
          })
        } else if (this.activeTool === 'portrait') {
          PortraitTool({
            caseId: this.caseId, caseLabel: this.caseLabel, deviceName: this.deviceName,
            onDone: (): void => { this.backHome(); }
          })
        } else if (this.activeTool === 'lineup') {
          LineupTool({
            caseId: this.caseId, caseLabel: this.caseLabel, deviceName: this.deviceName,
            onDone: (): void => { this.backHome(); }
          })
        } else if (this.activeTool === 'taskcard') {
          TaskCardTool({
            caseId: this.caseId, caseLabel: this.caseLabel, deviceName: this.deviceName,
            onDone: (): void => { this.backHome(); }
          })
        } else if (this.activeTool === 'checklist') {
          this.ChecklistView()
        } else if (this.activeTool === 'env') {
          this.EnvView()
        } else {
          this.HomeView()
        }
      }
      .width('100%')
      .padding({ left: 16, right: 16, top: 12, bottom: 16 })
    }
    .width('100%').height('100%')
    .enableScrollInteraction(!(this.activeTool === 'sketch' && this.sketchDrawing))
    .backgroundColor(Theme.BG_DEEP)
  }
}
