// 多人任务卡（本地支持，桌面接口契约预留）：
// - 手动新增/编辑任务卡（标题/描述/优先级/状态 pending·doing·done/关联 capture_type/截止时间），
//   本地持久化到 filesDir/taskcards/tasks_<case>.json；
// - 可选尝试 GET {agentBase}/capture/tasks?case_id=：200 合并桌面下发任务卡；404/失败仅本机任务卡并如实说明；
// - 完成任务卡时可附拍照或选择已有采集记录，上传 capture 携带 meta.task_id（capture.save 已保留 task_id）。
import { common } from '@kit.AbilityKit';
import { promptAction } from '@kit.ArkUI';
import { Theme } from '../theme/Theme';
import { FileUtil } from '../common/FileUtil';
import { sensorSnapshot } from '../common/SensorSnapshot';
import { presenceReporter } from '../common/PresenceReporter';
import { stepReporter, refs1 } from '../common/StepReporter';
import {
  CaptureUploadReq,
  CaptureUploadResult,
  GpsInfo,
  MediaPickResult,
  OrientationInfo,
  RecentCapture,
  captureService
} from './CaptureService';
import { formatBytes, formatDateTime } from './CapturePure';
import {
  TaskCard,
  createTaskCard,
  formatDueDate,
  isTaskOverdue,
  nextActionLabel,
  nextStatus,
  parseDueDate,
  priorityLabel,
  statusLabel,
  taskMetaForCapture,
  validateTaskCard
} from './TaskCardPure';
import { TaskFetchResult, taskCardStore } from './TaskCardStore';

interface PriorityChip {
  key: string;
  label: string;
}

const PRIORITY_CHIPS: PriorityChip[] = [
  { key: 'high', label: '高' },
  { key: 'medium', label: '中' },
  { key: 'low', label: '低' }
];
const CAPTURE_TYPE_CHIPS: string[] = ['photo', 'portrait', 'evidence', 'document', 'other'];

@Component
export struct TaskCardTool {
  @Prop caseId: string = '';
  @Prop caseLabel: string = '';
  @Prop deviceName: string = '';
  onDone: () => void = (): void => {};

  @State private tasks: TaskCard[] = [];
  @State private title: string = '';
  @State private description: string = '';
  @State private priority: string = 'medium';
  @State private captureType: string = 'photo';
  @State private dueText: string = '';
  @State private editingId: string = '';
  @State private sourceText: string = '本机任务卡';
  @State private notice: string = '';
  @State private error: string = '';
  @State private resultText: string = '';
  @State private resultOk: boolean = false;
  @State private resultWarn: boolean = false;
  @State private fetching: boolean = false;
  @State private attachBusy: boolean = false;
  @State private pendingDeleteId: string = '';
  @State private pickForTaskId: string = '';
  @State private recentList: RecentCapture[] = [];

  private ctxReady: boolean = false;
  private presenceReady: boolean = false;

  aboutToAppear(): void {
    const boot = async (): Promise<void> => {
      await this.ensureReady();
      this.reload();
      await this.fetchDesktop(false);
    };
    void boot();
    try {
      void sensorSnapshot.refresh();
    } catch (e) { /* ignore */ }
  }

  private caseKey(): string {
    const t: string = this.caseId.trim();
    return t.length > 0 ? t : '_default';
  }

  private async ensureReady(): Promise<boolean> {
    if (this.ctxReady) {
      return true;
    }
    try {
      const ctx: common.UIAbilityContext = getContext(this) as common.UIAbilityContext;
      if (!FileUtil.isReady()) {
        FileUtil.init(ctx);
      }
      await captureService.ensureInit(ctx);
      if (!this.presenceReady) {
        try {
          await presenceReporter.ensureInit(ctx);
          this.presenceReady = true;
        } catch (e) { /* presence 可选 */ }
      }
      this.ctxReady = true;
      return true;
    } catch (e) {
      this.error = `初始化失败：${JSON.stringify(e)}`;
      return false;
    }
  }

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

  private reload(): void {
    try {
      this.tasks = taskCardStore.load(this.caseKey(), Date.now());
    } catch (e) {
      this.tasks = [];
    }
    this.syncPresence();
  }

  private syncPresence(): void {
    try {
      const detail: Record<string, Object> = taskCardStore.presenceDetail(this.caseKey(), Date.now());
      detail['tool'] = 'taskcard';
      presenceReporter.setDetail(detail);
    } catch (e) { /* ignore */ }
  }

  private async fetchDesktop(showNotice: boolean): Promise<void> {
    if (this.fetching) {
      return;
    }
    this.fetching = true;
    try {
      if (!(await this.ensureReady())) {
        return;
      }
      const res: TaskFetchResult = await taskCardStore.fetchRemote(this.caseKey(), Date.now());
      this.sourceText = res.sourceText;
      if (res.ok) {
        this.tasks = res.tasks;
        if (showNotice) {
          this.notice = res.remoteCount > 0
            ? `已合并桌面任务卡 ${res.remoteCount} 条（共 ${res.merged} 条）`
            : '桌面返回 0 条任务卡，继续使用本机任务卡';
        }
      } else {
        this.reload();
        if (showNotice) {
          this.notice = res.httpStatus === 404
            ? '桌面未提供任务接口（HTTP 404），使用本机任务卡'
            : `未获取到桌面任务卡（${res.error}），使用本机任务卡`;
        }
      }
      this.error = '';
    } catch (e) {
      this.sourceText = `本机任务卡（拉取异常：${this.errText(e as Object)}）`;
    } finally {
      this.fetching = false;
    }
  }

  private clearForm(): void {
    this.title = '';
    this.description = '';
    this.priority = 'medium';
    this.captureType = 'photo';
    this.dueText = '';
    this.editingId = '';
  }

  private startEdit(t: TaskCard): void {
    this.editingId = t.id;
    this.title = t.title;
    this.description = t.description;
    this.priority = t.priority;
    this.captureType = t.capture_type;
    this.dueText = formatDueDate(t.due_at);
    this.error = '';
    this.notice = '正在编辑任务卡，修改后点“保存修改”';
  }

  private saveForm(): void {
    this.error = '';
    const t: string = this.title.trim();
    if (t.length === 0) {
      this.error = '请填写任务标题';
      return;
    }
    const dueMs: number = parseDueDate(this.dueText);
    if (dueMs === -1) {
      this.error = '截止日期格式应为 YYYY-MM-DD（可留空）';
      return;
    }
    const now: number = Date.now();
    const cards: TaskCard[] = taskCardStore.load(this.caseKey(), now);
    if (this.editingId.length > 0) {
      let found: boolean = false;
      for (let i: number = 0; i < cards.length; i++) {
        if (cards[i].id === this.editingId) {
          const old: TaskCard = cards[i];
          const updated: TaskCard = {
            id: old.id, task_id: old.task_id, case_id: old.case_id,
            title: t, description: this.description.trim(), priority: this.priority,
            status: old.status, capture_type: this.captureType.trim(), due_at: dueMs,
            source: old.source, created_at: old.created_at, updated_at: now,
            linked_capture_ids: old.linked_capture_ids.slice()
          };
          const errs: string[] = validateTaskCard(updated);
          if (errs.length > 0) {
            this.error = `校验失败：${errs.join('；')}`;
            return;
          }
          cards[i] = updated;
          found = true;
          const dup: Record<string, Object> = {};
          dup['priority'] = updated.priority;
          stepReporter.step('taskcard', 'updated', this.caseKey(), this.caseLabel, 'ok', dup,
            refs1('taskId', updated.task_id));
          break;
        }
      }
      if (!found) {
        this.error = '未找到要编辑的任务卡';
        return;
      }
      const saved: boolean = taskCardStore.save(this.caseKey(), cards, now);
      if (!saved) {
        this.error = '任务卡保存失败';
        return;
      }
      this.clearForm();
      this.reload();
      this.notice = '任务卡已更新并保存到本机';
      promptAction.showToast({ message: '任务卡已更新' });
      return;
    }
    const card: TaskCard = createTaskCard(this.caseKey(), t, this.description, this.priority,
      this.captureType, dueMs, now, Math.floor(Math.random() * 1000000));
    const errs: string[] = validateTaskCard(card);
    if (errs.length > 0) {
      this.error = `校验失败：${errs.join('；')}`;
      return;
    }
    cards.push(card);
    const saved: boolean = taskCardStore.save(this.caseKey(), cards, now);
    if (!saved) {
      this.error = '任务卡保存失败（本地存储未就绪）';
      return;
    }
    this.clearForm();
    this.reload();
    this.notice = `已新增任务卡（本机，task_id=${card.task_id}）`;
    promptAction.showToast({ message: '任务卡已新增' });
    const dcr: Record<string, Object> = {};
    dcr['priority'] = card.priority;
    dcr['captureType'] = card.capture_type;
    dcr['dueAt'] = card.due_at;
    stepReporter.step('taskcard', 'created', this.caseKey(), this.caseLabel, 'ok', dcr,
      refs1('taskId', card.task_id));
  }

  private cycleStatus(t: TaskCard): void {
    this.error = '';
    if (t.status === 'done' && this.attachBusy) {
      return;
    }
    const to: string = nextStatus(t.status);
    const res = taskCardStore.setStatus(this.caseKey(), t.id, to, Date.now());
    if (res.ok) {
      this.reload();
      this.notice = `任务「${t.title}」状态 → ${statusLabel(to)}`;
      const dcs: Record<string, Object> = {};
      dcs['status'] = to;
      stepReporter.step('taskcard', to === 'done' ? 'completed' : 'status_changed', this.caseKey(),
        this.caseLabel, 'ok', dcs, refs1('taskId', t.task_id));
    } else {
      this.error = res.error.length > 0 ? res.error : '状态更新失败';
      stepReporter.step('taskcard', 'status_changed', this.caseKey(), this.caseLabel, 'failed',
        undefined, refs1('taskId', t.task_id));
    }
  }

  private confirmDelete(id: string): void {
    let deletedTaskId: string = id;
    for (const t of this.tasks) {
      if (t.id === id) {
        deletedTaskId = t.task_id;
        break;
      }
    }
    taskCardStore.remove(this.caseKey(), id, Date.now());
    this.pendingDeleteId = '';
    this.reload();
    this.notice = '已删除任务卡（本机）';
    stepReporter.step('taskcard', 'deleted', this.caseKey(), this.caseLabel, 'ok', undefined,
      refs1('taskId', deletedTaskId));
  }

  // ===== 完成任务卡时附拍照 / 选择已有采集记录 =====

  private buildTaskCaptureMeta(task: TaskCard, attachment: string): Record<string, Object> {
    const device: string = this.deviceName.length > 0 ? this.deviceName : captureService.getDeviceModel();
    const meta: Record<string, Object> = {
      'source': 'harmony',
      'device': device,
      'capture_type': task.capture_type.length > 0 ? task.capture_type : 'photo',
      'task_attachment': attachment,
      'task_local_id': task.id
    };
    const tm: Record<string, Object> = taskMetaForCapture(task);
    const keys: string[] = Object.keys(tm);
    for (const k of keys) {
      meta[k] = tm[k];
    }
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
    captureService.applyTimeMeta(meta);
    return meta;
  }

  private finishAttach(task: TaskCard, captureId: string, uploadOk: boolean, uploaded: boolean, queued: boolean,
    r: CaptureUploadResult | null, label: string): void {
    // 服务端明确拒绝（failed_manual）不算待同步成功，不能把任务卡标记完成
    const manualRejected: boolean = r !== null && r.status === 'failed_manual';
    const queuedPending: boolean = queued && !manualRejected;
    if (uploadOk || queuedPending) {
      const linkedId: string = captureId.length > 0 ? captureId : `local_${Date.now()}`;
      taskCardStore.linkCapture(this.caseKey(), task.id, linkedId, true, Date.now());
      this.reload();
      this.resultOk = uploadOk;
      this.resultWarn = !uploadOk && queuedPending;
      this.resultText = uploadOk
        ? `任务「${task.title}」已完成并关联${label}：已上传${r !== null && r.code.length > 0 ? ' ' + r.code : ''}${r !== null && r.evidenceId.length > 0 ? ' · 证物 ' + r.evidenceId : ''}（meta.task_id=${task.task_id}）`
        : `任务「${task.title}」已完成并关联${label}：已加入待同步队列（联网后自动上传，meta.task_id=${task.task_id}）`;
      this.notice = uploadOk ? '任务卡已完成' : '采集已入待同步队列，任务卡已完成';
      promptAction.showToast({ message: uploadOk ? '任务卡完成并已上传' : '任务卡完成（采集待同步）' });
      const dref: Record<string, string> = {};
      dref['taskId'] = task.task_id;
      if (captureId.length > 0) { dref['captureId'] = captureId; }
      if (r !== null && r.evidenceId.length > 0) { dref['evidenceRef'] = r.evidenceId; }
      const dc: Record<string, Object> = {};
      dc['attachment'] = label;
      stepReporter.step('taskcard', 'completed', this.caseKey(), this.caseLabel,
        uploadOk ? 'ok' : 'queued', dc, dref);
    } else {
      this.resultOk = false;
      this.resultWarn = false;
      this.resultText = `任务「${task.title}」关联${label}未成功：${r !== null ? r.message : '未知错误'}`;
      this.error = this.resultText;
      const dref: Record<string, string> = {};
      dref['taskId'] = task.task_id;
      if (captureId.length > 0) { dref['captureId'] = captureId; }
      stepReporter.step('taskcard', 'completed', this.caseKey(), this.caseLabel, 'failed', undefined, dref);
    }
  }

  private async attachPhotoAndDone(task: TaskCard): Promise<void> {
    if (this.attachBusy) {
      return;
    }
    if (!(await this.ensureReady())) {
      return;
    }
    if (this.caseId.trim().length === 0) {
      this.error = '请先选择关联案件';
      return;
    }
    this.attachBusy = true;
    this.error = '';
    this.resultText = '';
    this.notice = '正在打开系统相机…';
    try {
      const r: MediaPickResult = await captureService.capturePhotoByCamera();
      if (r.cancelled) {
        this.error = r.message.length > 0 ? r.message : '';
        this.notice = '已取消拍照';
        return;
      }
      this.notice = '正在计算 SHA256 并上传任务照片…';
      let sha: string = '';
      try {
        sha = await captureService.sha256File(r.path);
      } catch (e) {
        this.error = `SHA256 计算失败：${this.errText(e as Object)}`;
        return;
      }
      const now: number = Date.now();
      const meta: Record<string, Object> = this.buildTaskCaptureMeta(task, 'photo');
      const req: CaptureUploadReq = {
        caseId: this.caseId.trim(),
        kind: 'photo',
        title: `任务卡-${task.title}-照片-${formatDateTime(now)}`,
        localPath: r.path,
        mime: r.mime.length > 0 ? r.mime : captureService.mimeOfFile(r.path),
        fileName: captureService.fileNameOf(r.path),
        meta: meta,
        sha256: sha,
        clientId: `cap_${now}_${Math.floor(Math.random() * 1000000)}`
      };
      const res: CaptureUploadResult = await captureService.uploadCapture(req);
      const capId: string = res.captureId.length > 0 ? res.captureId : req.clientId;
      this.finishAttach(task, capId, res.ok, res.ok, res.queued, res, '照片');
    } catch (e) {
      this.error = `附拍照失败：${this.errText(e as Object)}`;
    } finally {
      this.attachBusy = false;
    }
  }

  private openRecentPick(task: TaskCard): void {
    try {
      this.recentList = captureService.getRecent();
    } catch (e) {
      this.recentList = [];
    }
    this.pickForTaskId = task.id;
    this.error = '';
    this.notice = this.recentList.length > 0
      ? '请选择一条本机已有采集记录：将以其文件重新上传并携带 meta.task_id'
      : '暂无本机采集记录，可先使用“附拍照完成”';
  }

  private cancelRecentPick(): void {
    this.pickForTaskId = '';
    this.recentList = [];
  }

  private async attachRecentAndDone(task: TaskCard, rec: RecentCapture): Promise<void> {
    if (this.attachBusy) {
      return;
    }
    if (!(await this.ensureReady())) {
      return;
    }
    this.attachBusy = true;
    this.error = '';
    this.resultText = '';
    try {
      const path: string = rec.localPath;
      if (path.length === 0 || captureService.fileSize(path) <= 0) {
        this.error = '该采集记录的本地文件不存在，无法关联上传';
        return;
      }
      let sha: string = rec.sha256;
      if (sha.length !== 64) {
        try {
          sha = await captureService.sha256File(path);
        } catch (e) {
          this.error = `SHA256 计算失败：${this.errText(e as Object)}`;
          return;
        }
      }
      const now: number = Date.now();
      const meta: Record<string, Object> = this.buildTaskCaptureMeta(task, 'recent_capture');
      meta['linked_capture_id'] = rec.id;
      meta['linked_capture_title'] = rec.title;
      meta['linked_capture_kind'] = rec.kind;
      const req: CaptureUploadReq = {
        caseId: this.caseId.trim(),
        kind: rec.kind.length > 0 ? rec.kind : 'photo',
        title: `任务卡-${task.title}-关联-${rec.title}`,
        localPath: path,
        mime: rec.mime.length > 0 ? rec.mime : captureService.mimeOfFile(path),
        fileName: captureService.fileNameOf(path),
        meta: meta,
        sha256: sha,
        clientId: `cap_${now}_${Math.floor(Math.random() * 1000000)}`
      };
      this.notice = '正在上传关联采集记录…';
      const res: CaptureUploadResult = await captureService.uploadCapture(req);
      const capId: string = res.captureId.length > 0 ? res.captureId : req.clientId;
      this.finishAttach(task, capId, res.ok, res.ok, res.queued, res, `已有采集记录「${rec.title}」`);
      this.cancelRecentPick();
    } catch (e) {
      this.error = `关联已有采集记录失败：${this.errText(e as Object)}`;
    } finally {
      this.attachBusy = false;
    }
  }

  private taskMetaLine(t: TaskCard): string {
    const parts: string[] = [];
    parts.push(`优先级 ${priorityLabel(t.priority)}`);
    parts.push(`状态 ${statusLabel(t.status)}`);
    if (t.capture_type.length > 0) {
      parts.push(`采集类型 ${t.capture_type}`);
    }
    if (t.due_at > 0) {
      parts.push(`截止 ${formatDueDate(t.due_at)}${isTaskOverdue(t, Date.now()) ? '（已逾期）' : ''}`);
    }
    parts.push(t.source === 'desktop' ? '桌面下发' : '本机');
    if (t.linked_capture_ids.length > 0) {
      parts.push(`已关联 ${t.linked_capture_ids.length} 条采集`);
    }
    return parts.join(' · ');
  }

  @Builder
  TaskRow(t: TaskCard) {
    Column({ space: 5 }) {
      Row({ space: 6 }) {
        Text(t.title).fontSize(13).fontWeight(FontWeight.Medium).fontColor(Theme.TEXT_PRIMARY).layoutWeight(1)
          .maxLines(1).textOverflow({ overflow: TextOverflow.Ellipsis })
        Text(statusLabel(t.status)).fontSize(10)
          .fontColor(t.status === 'done' ? Theme.SUCCESS : (t.status === 'doing' ? Theme.WARNING : Theme.QUANTUM_BLUE))
          .padding({ left: 6, right: 6, top: 3, bottom: 3 })
          .backgroundColor(Theme.GLASS_STRONG).borderRadius(6)
      }.width('100%')
      if (t.description.length > 0) {
        Text(t.description).fontSize(11).fontColor(Theme.TEXT_SECONDARY).width('100%').maxLines(3)
          .textOverflow({ overflow: TextOverflow.Ellipsis })
      }
      Text(this.taskMetaLine(t)).fontSize(9).fontColor(Theme.TEXT_TERTIARY).width('100%')
      Row({ space: 6 }) {
        Text(nextActionLabel(t.status)).fontSize(10).fontColor(Theme.QUANTUM_BLUE)
          .padding({ left: 8, right: 8, top: 5, bottom: 5 }).backgroundColor(Theme.GLASS_STRONG).borderRadius(8)
          .onClick((): void => { this.cycleStatus(t); })
        Text('编辑').fontSize(10).fontColor(Theme.TEXT_PRIMARY)
          .padding({ left: 8, right: 8, top: 5, bottom: 5 }).backgroundColor(Theme.GLASS_STRONG).borderRadius(8)
          .onClick((): void => { this.startEdit(t); })
        Text('删除').fontSize(10).fontColor(Theme.ERROR)
          .padding({ left: 8, right: 8, top: 5, bottom: 5 }).backgroundColor('rgba(239,68,68,0.08)').borderRadius(8)
          .onClick((): void => {
            this.pendingDeleteId = this.pendingDeleteId === t.id ? '' : t.id;
          })
      }.width('100%')
      if (this.pendingDeleteId === t.id) {
        Row({ space: 8 }) {
          Text('确认删除该任务卡？').fontSize(10).fontColor(Theme.WARNING).layoutWeight(1)
          Text('取消').fontSize(10).fontColor(Theme.TEXT_SECONDARY)
            .padding({ left: 6, right: 6, top: 4, bottom: 4 })
            .onClick((): void => { this.pendingDeleteId = ''; })
          Text('确认删除').fontSize(10).fontColor(Theme.ERROR)
            .padding({ left: 6, right: 6, top: 4, bottom: 4 })
            .onClick((): void => { this.confirmDelete(t.id); })
        }.width('100%').padding(6).backgroundColor('rgba(239,68,68,0.06)').borderRadius(8)
      }
      Row({ space: 6 }) {
        Button(this.attachBusy ? '处理中…' : '附拍照并完成').layoutWeight(1).height(34).type(ButtonType.Capsule)
          .backgroundColor(Theme.ACCENT_PURPLE).fontColor('#FFFFFF').fontSize(10)
          .enabled(!this.attachBusy)
          .onClick((): void => { void this.attachPhotoAndDone(t); })
        Button(this.pickForTaskId === t.id ? '收起采集记录' : '选择已有采集记录').layoutWeight(1).height(34).type(ButtonType.Capsule)
          .backgroundColor(Theme.GLASS_STRONG).fontColor(Theme.TEXT_PRIMARY).fontSize(10)
          .enabled(!this.attachBusy)
          .onClick((): void => {
            if (this.pickForTaskId === t.id) {
              this.cancelRecentPick();
            } else {
              this.openRecentPick(t);
            }
          })
      }.width('100%')
      if (this.pickForTaskId === t.id) {
        Column({ space: 4 }) {
          Text('选择已有采集记录（以其文件重新上传并写入 meta.task_id）：').fontSize(10)
            .fontColor(Theme.TEXT_SECONDARY).width('100%')
          if (this.recentList.length === 0) {
            Text('暂无本机采集记录').fontSize(10).fontColor(Theme.TEXT_TERTIARY).width('100%')
          }
          ForEach(this.recentList.slice(0, 12), (rec: RecentCapture) => {
            Row({ space: 6 }) {
              Text(rec.kind).fontSize(9).fontColor('#FFFFFF').backgroundColor(Theme.QUANTUM_BLUE)
                .borderRadius(5).padding({ left: 5, right: 5, top: 2, bottom: 2 })
              Text(`${rec.title} · ${formatDateTime(rec.at)} · ${formatBytes(rec.size)}`)
                .fontSize(10).fontColor(Theme.TEXT_PRIMARY).layoutWeight(1).maxLines(1)
                .textOverflow({ overflow: TextOverflow.Ellipsis })
              Text('关联').fontSize(10).fontColor(Theme.QUANTUM_BLUE)
                .onClick((): void => { void this.attachRecentAndDone(t, rec); })
            }.width('100%').padding({ top: 4, bottom: 4 })
            .onClick((): void => { void this.attachRecentAndDone(t, rec); })
          }, (rec: RecentCapture, idx: number): string => `${t.id}_${rec.id}_${idx}`)
        }.width('100%').padding(8).backgroundColor('rgba(47,107,255,0.06)').borderRadius(8)
      }
    }
    .width('100%').padding(10).backgroundColor(Theme.GLASS_CARD).borderRadius(12)
    .border({ width: 1, color: Theme.GLASS_BORDER })
  }

  build() {
    Column({ space: 10 }) {
      Row({ space: 8 }) {
        Text('现场任务卡').fontSize(18).fontWeight(FontWeight.Bold).fontColor(Theme.TEXT_PRIMARY).layoutWeight(1)
        Text('返回采集中心').fontSize(11).fontColor(Theme.QUANTUM_BLUE).onClick((): void => { this.onDone(); })
      }.width('100%')

      Text(this.caseId.length > 0 ? `关联案件：${this.caseLabel.length > 0 ? this.caseLabel : this.caseId}` : '未选择案件：任务卡按 _default 保存，建议先在采集中心选择案件')
        .fontSize(11).fontColor(this.caseId.length > 0 ? Theme.TEXT_SECONDARY : Theme.WARNING).width('100%')

      Column({ space: 4 }) {
        Row({ space: 8 }) {
          Text(`数据来源：${this.sourceText}`).fontSize(11).fontColor(Theme.TEXT_SECONDARY).layoutWeight(1)
          Text(this.fetching ? '同步中…' : '同步桌面任务卡').fontSize(11).fontColor(Theme.QUANTUM_BLUE)
            .onClick((): void => { if (!this.fetching) { void this.fetchDesktop(true); } })
        }.width('100%')
        Text('可选接口：GET /capture/tasks?case_id=；桌面返回 200 时合并下发任务卡，404 或不可用时仅使用本机任务卡（不造假数据）。')
          .fontSize(9).fontColor(Theme.TEXT_TERTIARY).width('100%')
      }.width('100%').padding(10).backgroundColor(Theme.GLASS_CARD).borderRadius(12)
      .border({ width: 1, color: Theme.GLASS_BORDER })

      Column({ space: 6 }) {
        Text(this.editingId.length > 0 ? '编辑任务卡' : '新增任务卡').fontSize(12).fontWeight(FontWeight.Medium)
          .fontColor(Theme.TEXT_PRIMARY).width('100%')
        TextInput({ placeholder: '标题（必填）', text: this.title })
          .onChange((v: string): void => { this.title = v; })
        TextInput({ placeholder: '描述（可空）', text: this.description })
          .onChange((v: string): void => { this.description = v; })
        Row({ space: 6 }) {
          Text('优先级').fontSize(11).fontColor(Theme.TEXT_SECONDARY)
          ForEach(PRIORITY_CHIPS, (p: PriorityChip) => {
            Text(p.label).fontSize(11)
              .fontColor(this.priority === p.key ? '#FFFFFF' : Theme.TEXT_PRIMARY)
              .backgroundColor(this.priority === p.key ? Theme.QUANTUM_BLUE : Theme.GLASS_STRONG)
              .padding({ left: 10, right: 10, top: 5, bottom: 5 }).borderRadius(8)
              .onClick((): void => { this.priority = p.key; })
          }, (p: PriorityChip) => p.key)
        }.width('100%')
        Flex({ wrap: FlexWrap.Wrap, alignItems: ItemAlign.Center }) {
          Text('采集类型').fontSize(11).fontColor(Theme.TEXT_SECONDARY).margin({ right: 6, bottom: 4 })
          ForEach(CAPTURE_TYPE_CHIPS, (ct: string) => {
            Text(ct).fontSize(10)
              .fontColor(this.captureType === ct ? '#FFFFFF' : Theme.TEXT_PRIMARY)
              .backgroundColor(this.captureType === ct ? Theme.QUANTUM_BLUE : Theme.GLASS_STRONG)
              .padding({ left: 8, right: 8, top: 5, bottom: 5 }).borderRadius(8)
              .margin({ right: 6, bottom: 4 })
              .onClick((): void => { this.captureType = ct; })
          }, (ct: string) => ct)
        }.width('100%')
        TextInput({ placeholder: '截止日期 YYYY-MM-DD（可空）', text: this.dueText })
          .onChange((v: string): void => { this.dueText = v; })
        Row({ space: 8 }) {
          Button(this.editingId.length > 0 ? '保存修改' : '新增任务卡').layoutWeight(1).height(40).type(ButtonType.Capsule)
            .backgroundColor(Theme.QUANTUM_BLUE).fontColor('#FFFFFF').fontSize(12)
            .onClick((): void => { this.saveForm(); })
          if (this.editingId.length > 0) {
            Button('取消编辑').layoutWeight(1).height(40).type(ButtonType.Capsule)
              .backgroundColor(Theme.GLASS_STRONG).fontColor(Theme.TEXT_PRIMARY).fontSize(12)
              .onClick((): void => { this.clearForm(); })
          }
        }.width('100%')
      }.width('100%').padding(10).backgroundColor(Theme.GLASS_CARD).borderRadius(12)
      .border({ width: 1, color: Theme.GLASS_BORDER })

      Text(`任务列表（${this.tasks.length} 条）`).fontSize(12).fontWeight(FontWeight.Medium)
        .fontColor(Theme.TEXT_PRIMARY).width('100%')
      if (this.tasks.length === 0) {
        Text('暂无任务卡：可在上方新增，或尝试同步桌面任务卡').fontSize(10).fontColor(Theme.TEXT_TERTIARY).width('100%')
      }
      ForEach(this.tasks, (t: TaskCard) => {
        this.TaskRow(t)
      }, (t: TaskCard): string => `${t.id}_${t.status}_${t.updated_at}_${t.title}_${t.priority}_${t.linked_capture_ids.length}_${this.pickForTaskId === t.id}_${this.pendingDeleteId === t.id}_${this.attachBusy}`)

      if (this.notice.length > 0) {
        Text(this.notice).fontSize(11).fontColor(Theme.TEXT_SECONDARY).width('100%')
      }
      if (this.error.length > 0) {
        Text(this.error).fontSize(11).fontColor(Theme.ERROR).width('100%').padding(8)
          .backgroundColor('rgba(239,68,68,0.06)').borderRadius(8)
      }
      if (this.resultText.length > 0) {
        Text(this.resultText).fontSize(11)
          .fontColor(this.resultOk ? Theme.SUCCESS : (this.resultWarn ? Theme.WARNING : Theme.ERROR))
          .width('100%').padding(8).backgroundColor(Theme.GLASS_CARD).borderRadius(10)
      }
      Text('说明：任务卡本地持久化于应用沙箱 taskcards 目录；完成任务时附带的照片/已有采集记录上传时携带 meta.task_id（capture.save 契约保留该字段）。')
        .fontSize(9).fontColor(Theme.TEXT_TERTIARY).width('100%')
    }
    .width('100%').padding(12)
  }
}
