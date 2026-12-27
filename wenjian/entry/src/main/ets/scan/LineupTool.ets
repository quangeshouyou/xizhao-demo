// 辨认列队：规范化人像照片采集记录（仅记录采集，不做自动人脸识别/比对）。
// 流程：拍摄/选取 2-8 张人像 → 填写编号与身份标签（可标记目标位置仅记录到 meta/不显示在列队预览）→
// 统一背景/光照提示 + 质量分析（亮度/清晰度）→ 网格/横排 Canvas 布局预览 →
// 每张上传 capture.save kind=portrait，meta.lineup={group_id, position, label, total, purpose, sha256,...}。
import { common } from '@kit.AbilityKit';
import { promptAction } from '@kit.ArkUI';
import { Theme } from '../theme/Theme';
import { stepReporter, refs1 } from '../common/StepReporter';
import { FileUtil } from '../common/FileUtil';
import { sensorSnapshot } from '../common/SensorSnapshot';
import {
  CaptureUploadReq,
  CaptureUploadResult,
  GpsInfo,
  MediaPickResult,
  OrientationInfo,
  captureService
} from './CaptureService';
import {
  ImageQualityResult,
  formatBytes
} from './CapturePure';
import {
  LINEUP_MAX,
  LINEUP_MIN,
  LineupCell,
  LineupEntryInput,
  LineupMeta,
  LineupValidation,
  buildLineupMeta,
  lineupLayout,
  lineupMetaToRecord,
  lineupSummary,
  newLineupGroupId,
  normalizeLineupLabel,
  validateLineupEntries
} from './LineupPure';

interface LineupEntry {
  key: string;
  path: string;
  name: string;
  size: number;
  sha: string;
  label: string;
  markedTarget: boolean;
  qualityOk: boolean;
  qualityWarnings: string[];
  qualityText: string;
  statusText: string;
  uploaded: boolean;
  queued: boolean;
}

interface LayoutModeTab {
  key: string;
  label: string;
}

const LINEUP_MODES: LayoutModeTab[] = [
  { key: 'grid', label: '网格' },
  { key: 'row', label: '横排' }
];
const LINEUP_PREVIEW_W: number = 300;
const LINEUP_PREVIEW_H: number = 220;

@Component
export struct LineupTool {
  @Prop caseId: string = '';
  @Prop caseLabel: string = '';
  @Prop deviceName: string = '';
  onDone: () => void = (): void => {};

  @State private entries: LineupEntry[] = [];
  @State private groupId: string = '';
  @State private groupCreatedAt: number = 0;
  @State private purpose: string = '';
  @State private layoutMode: string = 'grid';
  @State private adding: boolean = false;
  @State private uploading: boolean = false;
  @State private notice: string = '请依次拍摄或选择 2-8 张人像照片（统一背景与光照）';
  @State private error: string = '';
  @State private progressText: string = '';
  @State private resultText: string = '';
  @State private resultOk: boolean = false;
  @State private resultWarn: boolean = false;

  private ctx: CanvasRenderingContext2D = new CanvasRenderingContext2D(new RenderingContextSettings(true));
  private canvasReady: boolean = false;
  private ctxReady: boolean = false;
  private keySeq: number = 0;

  aboutToAppear(): void {
    try {
      void sensorSnapshot.refresh();
    } catch (e) { /* ignore */ }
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
      this.ctxReady = true;
      return true;
    } catch (e) {
      this.error = `初始化采集服务失败：${JSON.stringify(e)}`;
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

  private thumbUri(path: string): string {
    return path.startsWith('file://') ? path : `file://${path}`;
  }

  private ensureGroup(): void {
    if (this.groupId.length === 0) {
      const now: number = Date.now();
      this.groupId = newLineupGroupId(now, Math.floor(Math.random() * 1000000));
      this.groupCreatedAt = now;
    }
  }

  private updateEntry(idx: number, patch: LineupEntry): void {
    const next: LineupEntry[] = this.entries.slice();
    if (idx >= 0 && idx < next.length) {
      next[idx] = patch;
      this.entries = next;
    }
  }

  private validationInputs(): LineupEntryInput[] {
    const out: LineupEntryInput[] = [];
    for (let i: number = 0; i < this.entries.length; i++) {
      const e: LineupEntry = this.entries[i];
      out.push({
        group_id: this.groupId,
        position: i + 1,
        label: e.label,
        file_name: e.name,
        sha256: e.sha,
        marked_target: e.markedTarget,
        quality_ok: e.qualityOk,
        quality_warnings: e.qualityWarnings
      });
    }
    return out;
  }

  private currentValidation(): LineupValidation {
    return validateLineupEntries(this.validationInputs(), this.groupId);
  }

  private labels(): string[] {
    const out: string[] = [];
    for (const e of this.entries) {
      out.push(e.label);
    }
    return out;
  }

  private targetPosition(): number {
    for (let i: number = 0; i < this.entries.length; i++) {
      if (this.entries[i].markedTarget) {
        return i + 1;
      }
    }
    return 0;
  }

  // ===== 添加/移除人像 =====

  private async addCandidate(useCamera: boolean): Promise<void> {
    if (this.adding || this.uploading) {
      return;
    }
    if (!(await this.ensureReady())) {
      return;
    }
    if (this.entries.length >= LINEUP_MAX) {
      this.error = `最多 ${LINEUP_MAX} 张人像`;
      return;
    }
    this.error = '';
    this.adding = true;
    this.notice = useCamera ? '正在打开系统相机…' : '请选择人像照片…';
    try {
      let r: MediaPickResult;
      if (useCamera) {
        r = await captureService.capturePhotoByCamera();
      } else {
        r = await captureService.pickImageFromGallery();
      }
      if (r.cancelled) {
        if (r.message.length > 0) {
          this.error = r.message;
        }
        this.notice = '';
        return;
      }
      this.ensureGroup();
      const pos: number = this.entries.length + 1;
      let sha: string = '';
      try {
        sha = await captureService.sha256File(r.path);
      } catch (e) {
        this.error = `计算 SHA256 失败：${this.errText(e as Object)}`;
        return;
      }
      let qOk: boolean = false;
      let qWarn: string[] = [];
      let qText: string = '';
      try {
        const q: ImageQualityResult = await captureService.analyzeImageQuality(r.path);
        if (q.ok) {
          qOk = q.warnings.length === 0;
          qWarn = q.warnings.slice();
          qText = q.summary;
        } else {
          qOk = false;
          qWarn = [`质量分析失败：${q.error}`];
          qText = qWarn[0];
        }
      } catch (e) {
        qOk = false;
        qWarn = [`质量分析异常：${this.errText(e as Object)}`];
        qText = qWarn[0];
      }
      const entry: LineupEntry = {
        key: `lu_e_${Date.now()}_${++this.keySeq}`,
        path: r.path,
        name: captureService.fileNameOf(r.path),
        size: r.size,
        sha: sha,
        label: normalizeLineupLabel('', pos),
        markedTarget: false,
        qualityOk: qOk,
        qualityWarnings: qWarn,
        qualityText: qText,
        statusText: '待上传',
        uploaded: false,
        queued: false
      };
      const next: LineupEntry[] = this.entries.slice();
      next.push(entry);
      this.entries = next;
      this.notice = `已添加 ${pos}号（${formatBytes(r.size)} · SHA256 ${sha.substring(0, 12)}…）${qOk ? '' : ' · 质量提示：' + qWarn.join('；')}`;
      this.resultText = '';
      this.redrawPreview();
    } catch (e) {
      this.error = `添加人像失败：${this.errText(e as Object)}`;
    } finally {
      this.adding = false;
    }
  }

  private removeEntry(idx: number): void {
    if (this.uploading) {
      return;
    }
    const next: LineupEntry[] = [];
    for (let i: number = 0; i < this.entries.length; i++) {
      if (i !== idx) {
        const e: LineupEntry = this.entries[i];
        next.push({
          key: e.key, path: e.path, name: e.name, size: e.size, sha: e.sha, label: e.label,
          markedTarget: e.markedTarget, qualityOk: e.qualityOk, qualityWarnings: e.qualityWarnings,
          qualityText: e.qualityText, statusText: '待上传', uploaded: false, queued: false
        });
      }
    }
    this.entries = next;
    if (next.length === 0) {
      this.groupId = '';
      this.groupCreatedAt = 0;
    }
    this.resultText = '';
    this.notice = `已移除，当前 ${next.length} 张`;
    this.redrawPreview();
  }

  private updateLabel(idx: number, value: string): void {
    if (idx < 0 || idx >= this.entries.length) {
      return;
    }
    const e: LineupEntry = this.entries[idx];
    const patched: LineupEntry = {
      key: e.key, path: e.path, name: e.name, size: e.size, sha: e.sha,
      label: value.substring(0, 40), markedTarget: e.markedTarget,
      qualityOk: e.qualityOk, qualityWarnings: e.qualityWarnings, qualityText: e.qualityText,
      statusText: e.statusText, uploaded: e.uploaded, queued: e.queued
    };
    this.updateEntry(idx, patched);
    this.redrawPreview();
  }

  /** 标记目标位置：仅记录在 meta.lineup.marked_target（列队预览与照片上均不显示任何目标提示） */
  private toggleTarget(idx: number): void {
    if (idx < 0 || idx >= this.entries.length) {
      return;
    }
    const next: LineupEntry[] = [];
    for (let i: number = 0; i < this.entries.length; i++) {
      const e: LineupEntry = this.entries[i];
      const isTarget: boolean = i === idx ? !e.markedTarget : false;
      next.push({
        key: e.key, path: e.path, name: e.name, size: e.size, sha: e.sha,
        label: e.label, markedTarget: isTarget, qualityOk: e.qualityOk,
        qualityWarnings: e.qualityWarnings, qualityText: e.qualityText,
        statusText: e.statusText, uploaded: e.uploaded, queued: e.queued
      });
    }
    this.entries = next;
    this.notice = this.targetPosition() > 0
      ? `已记录目标位置：${this.targetPosition()}号（仅写入 meta，不在列队预览中显示）`
      : '已取消目标标记';
    this.redrawPreview();
  }

  private setLayoutMode(mode: string): void {
    this.layoutMode = mode;
    this.redrawPreview();
  }

  // ===== 列队布局预览（Canvas） =====

  private redrawPreview(): void {
    if (!this.canvasReady) {
      return;
    }
    const ctx: CanvasRenderingContext2D = this.ctx;
    ctx.clearRect(0, 0, LINEUP_PREVIEW_W, LINEUP_PREVIEW_H);
    ctx.fillStyle = '#F8FAFC';
    ctx.fillRect(0, 0, LINEUP_PREVIEW_W, LINEUP_PREVIEW_H);
    if (this.entries.length === 0) {
      ctx.fillStyle = '#94A3B8';
      ctx.font = '13px sans-serif';
      ctx.fillText('列队预览：请添加 2-8 张人像', 62, LINEUP_PREVIEW_H / 2);
      return;
    }
    const cells: LineupCell[] = lineupLayout(this.entries.length, LINEUP_PREVIEW_W, LINEUP_PREVIEW_H, this.layoutMode);
    for (const cell of cells) {
      if (cell.position < 1 || cell.position > this.entries.length) {
        continue;
      }
      const e: LineupEntry = this.entries[cell.position - 1];
      ctx.fillStyle = '#FFFFFF';
      ctx.fillRect(cell.x, cell.y, cell.w, cell.h);
      try {
        const bmp: ImageBitmap = new ImageBitmap(this.thumbUri(e.path));
        ctx.drawImage(bmp, cell.x + 1, cell.y + 1, cell.w - 2, cell.h - 2);
      } catch (err) { /* 缩略图加载失败仅显示编号 */ }
      ctx.strokeStyle = '#CBD5E1';
      ctx.lineWidth = 1;
      ctx.strokeRect(cell.x, cell.y, cell.w, cell.h);
      ctx.fillStyle = 'rgba(15,23,42,0.72)';
      ctx.fillRect(cell.x + 2, cell.y + 2, 38, 17);
      ctx.fillStyle = '#FFFFFF';
      ctx.font = '11px sans-serif';
      ctx.fillText(`${cell.position}号`, cell.x + 6, cell.y + 15);
      ctx.fillStyle = 'rgba(15,23,42,0.72)';
      ctx.fillRect(cell.x + 2, cell.y + cell.h - 17, Math.max(20, cell.w - 4), 15);
      ctx.fillStyle = '#FFFFFF';
      ctx.font = '10px sans-serif';
      ctx.fillText(e.label, cell.x + 5, cell.y + cell.h - 6);
    }
  }

  // ===== 上传 =====

  private async uploadLineup(): Promise<void> {
    if (this.uploading || this.adding) {
      return;
    }
    if (!(await this.ensureReady())) {
      return;
    }
    if (this.caseId.trim().length === 0) {
      this.error = '请先在顶部选择关联案件';
      return;
    }
    const v: LineupValidation = this.currentValidation();
    if (!v.ok) {
      this.error = `列队校验未通过：${v.errors.join('；')}`;
      return;
    }
    this.uploading = true;
    this.error = '';
    this.resultText = '';
    this.progressText = '';
    const dstart: Record<string, Object> = {};
    dstart['entries'] = this.entries.length;
    stepReporter.step('lineup', 'upload_started', this.caseId, this.caseLabel, 'started', dstart,
      refs1('taskId', this.groupId));
    try {
      await sensorSnapshot.refresh();
    } catch (e) { /* 传感器不可用不影响列队上传 */ }
    const device: string = this.deviceName.length > 0 ? this.deviceName : captureService.getDeviceModel();
    const total: number = this.entries.length;
    const targetPos: number = this.targetPosition();
    let okCount: number = 0;
    let pendingCount: number = 0;
    let failCount: number = 0;
    const lines: string[] = [];
    for (let i: number = 0; i < total; i++) {
      const e: LineupEntry = this.entries[i];
      const pos: number = i + 1;
      // 重试时跳过已上传/已待同步的条目，避免重复记录
      if (e.uploaded) {
        okCount++;
        lines.push(`${pos}号 ${e.label}：已上传（跳过重复上传）`);
        continue;
      }
      if (e.queued) {
        pendingCount++;
        lines.push(`${pos}号 ${e.label}：待同步（跳过重复上传）`);
        continue;
      }
      this.progressText = `正在上传 ${pos}/${total}（${e.label}）…`;
      let sha: string = e.sha;
      if (sha.length !== 64) {
        try {
          sha = await captureService.sha256File(e.path);
        } catch (err) {
          failCount++;
          lines.push(`${pos}号 失败：SHA256 计算失败`);
          this.setEntryStatus(i, '失败', false, false);
          continue;
        }
      }
      const now: number = Date.now();
      const title: string = `辨认列队-${this.groupId}-${pos}号-${e.label}`;
      const meta: Record<string, Object> = {
        'source': 'harmony',
        'device': device,
        'capture_type': '辨认照片',
        'lineup_purpose': this.purpose.trim(),
        'lineup_target_position': targetPos,
        'lineup_no_auto_face_match': true
      };
      const lm: LineupMeta = buildLineupMeta(this.groupId, pos, e.label, total, this.purpose.trim(),
        e.name, sha, e.markedTarget, this.groupCreatedAt);
      meta['lineup'] = lineupMetaToRecord(lm);
      if (!e.qualityOk && e.qualityWarnings.length > 0) {
        meta['quality_warnings'] = e.qualityWarnings;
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
      const req: CaptureUploadReq = {
        caseId: this.caseId.trim(),
        kind: 'portrait',
        title: title,
        localPath: e.path,
        mime: captureService.mimeOfFile(e.path),
        fileName: e.name,
        meta: meta,
        sha256: sha,
        clientId: `cap_${now}_${pos}_${Math.floor(Math.random() * 1000000)}`
      };
      try {
        const r: CaptureUploadResult = await captureService.uploadCapture(req);
        if (r.ok) {
          okCount++;
          this.setEntryStatus(i, '已上传', true, false);
          lines.push(`${pos}号 ${e.label}：已上传${r.code.length > 0 ? ' ' + r.code : ''} · SHA256 ${sha.substring(0, 12)}…`);
        } else if (r.queued) {
          pendingCount++;
          this.setEntryStatus(i, r.status === 'failed_manual' ? '需人工处理' : '待同步', false, r.status !== 'failed_manual');
          lines.push(`${pos}号 ${e.label}：${r.status === 'failed_manual' ? '需人工处理' : '待同步'}（${r.message}）`);
        } else {
          failCount++;
          this.setEntryStatus(i, '失败', false, false);
          lines.push(`${pos}号 ${e.label}：失败（${r.message}）`);
        }
      } catch (err2) {
        failCount++;
        this.setEntryStatus(i, '失败', false, false);
        lines.push(`${pos}号 ${e.label}：异常（${this.errText(err2 as Object)}）`);
      }
    }
    this.resultOk = failCount === 0 && pendingCount === 0;
    this.resultWarn = failCount === 0 && pendingCount > 0;
    const summary: string = lineupSummary(this.labels());
    this.resultText = `记录摘要：${summary}\n组号：${this.groupId} · 共 ${total} 张 · 成功 ${okCount} · 待同步 ${pendingCount} · 失败 ${failCount}\n${lines.join('\n')}\n仅记录采集，不做自动人脸比对。`;
    this.progressText = '';
    this.uploading = false;
    promptAction.showToast({ message: failCount === 0 ? '辨认列队记录已保存' : '部分照片未成功上传' });
    const dres: Record<string, Object> = {};
    dres['total'] = total;
    dres['ok'] = okCount;
    dres['queued'] = pendingCount;
    dres['failed'] = failCount;
    stepReporter.step('lineup', 'uploaded', this.caseId, this.caseLabel,
      failCount === 0 ? (pendingCount > 0 ? 'queued' : 'ok') : 'failed', dres,
      refs1('taskId', this.groupId));
  }

  private setEntryStatus(idx: number, statusText: string, uploaded: boolean, queued: boolean): void {
    if (idx < 0 || idx >= this.entries.length) {
      return;
    }
    const e: LineupEntry = this.entries[idx];
    const patched: LineupEntry = {
      key: e.key, path: e.path, name: e.name, size: e.size, sha: e.sha,
      label: e.label, markedTarget: e.markedTarget, qualityOk: e.qualityOk,
      qualityWarnings: e.qualityWarnings, qualityText: e.qualityText,
      statusText: statusText, uploaded: uploaded, queued: queued
    };
    this.updateEntry(idx, patched);
  }

  @Builder
  EntryRow(entry: LineupEntry, idx: number) {
    Column({ space: 4 }) {
      Row({ space: 8 }) {
        Text(`${idx + 1}号`).fontSize(12).fontWeight(FontWeight.Bold).fontColor(Theme.QUANTUM_BLUE).width(30)
        Image(this.thumbUri(entry.path))
          .width(46).height(46).objectFit(ImageFit.Cover).borderRadius(6)
        Column({ space: 2 }) {
          TextInput({ placeholder: '身份标签，如 王某', text: entry.label })
            .height(34).fontSize(12)
            .onChange((v: string): void => { this.updateLabel(idx, v); })
          Text(`${entry.name} · ${formatBytes(entry.size)} · SHA256 ${entry.sha.substring(0, 12)}…`)
            .fontSize(9).fontColor(Theme.TEXT_TERTIARY).width('100%')
            .maxLines(1).textOverflow({ overflow: TextOverflow.Ellipsis })
        }.layoutWeight(1)
      }.width('100%')
      Row({ space: 8 }) {
        Text(entry.qualityOk ? '✓ 亮度/清晰度正常' : `⚠ ${entry.qualityText}`)
          .fontSize(9).fontColor(entry.qualityOk ? Theme.SUCCESS : Theme.WARNING).layoutWeight(1)
          .maxLines(2).textOverflow({ overflow: TextOverflow.Ellipsis })
        Text(entry.markedTarget ? '★ 目标(仅meta)' : '标记目标')
          .fontSize(9)
          .fontColor(entry.markedTarget ? '#FFFFFF' : Theme.TEXT_SECONDARY)
          .backgroundColor(entry.markedTarget ? Theme.WARNING : Theme.GLASS_STRONG)
          .padding({ left: 6, right: 6, top: 4, bottom: 4 }).borderRadius(6)
          .onClick((): void => { this.toggleTarget(idx); })
        Text('移除')
          .fontSize(10).fontColor(Theme.ERROR)
          .padding({ left: 6, right: 6, top: 4, bottom: 4 })
          .onClick((): void => { this.removeEntry(idx); })
      }.width('100%')
      Text(`状态：${entry.statusText}`).fontSize(9)
        .fontColor(entry.uploaded ? Theme.SUCCESS : (entry.queued ? Theme.WARNING : Theme.TEXT_TERTIARY))
        .width('100%')
    }
    .width('100%').padding(8).backgroundColor(Theme.GLASS_CARD).borderRadius(10)
    .border({ width: 1, color: Theme.GLASS_BORDER })
  }

  build() {
    Column({ space: 10 }) {
      Row({ space: 8 }) {
        Text('辨认列队采集').fontSize(18).fontWeight(FontWeight.Bold).fontColor(Theme.TEXT_PRIMARY).layoutWeight(1)
        Text('返回采集中心').fontSize(11).fontColor(Theme.QUANTUM_BLUE).onClick((): void => { this.onDone(); })
      }.width('100%')

      Text(this.caseId.length > 0 ? `关联案件：${this.caseLabel.length > 0 ? this.caseLabel : this.caseId}` : '未选择案件：请返回采集中心顶部选择案件')
        .fontSize(11).fontColor(this.caseId.length > 0 ? Theme.TEXT_SECONDARY : Theme.WARNING).width('100%')

      Column({ space: 4 }) {
        Text('仅记录采集：不做自动人脸识别/比对，也不在照片或预览上标注目标身份')
          .fontSize(11).fontColor(Theme.QUANTUM_BLUE).width('100%')
        Text('要求：2-8 张人像；统一背景、光线充足、正面免冠、避免逆光/阴影/遮挡；建议同距离同高度拍摄')
          .fontSize(10).fontColor(Theme.TEXT_TERTIARY).width('100%')
      }.width('100%').padding(8).backgroundColor(Theme.GLASS_CARD).borderRadius(10)
      .border({ width: 1, color: Theme.GLASS_BORDER })

      Row({ space: 8 }) {
        Button(this.adding ? '处理中…' : '拍照添加人像').layoutWeight(1).height(44).type(ButtonType.Capsule)
          .backgroundColor(Theme.QUANTUM_BLUE).fontColor('#FFFFFF').fontSize(12)
          .enabled(!this.adding && !this.uploading && this.entries.length < LINEUP_MAX)
          .onClick((): void => { void this.addCandidate(true); })
        Button('相册选择人像').layoutWeight(1).height(44).type(ButtonType.Capsule)
          .backgroundColor(Theme.GLASS_STRONG).fontColor(Theme.TEXT_PRIMARY).fontSize(12)
          .enabled(!this.adding && !this.uploading && this.entries.length < LINEUP_MAX)
          .onClick((): void => { void this.addCandidate(false); })
      }.width('100%')

      TextInput({ placeholder: '辨认目的/案由（可选，写入 meta.lineup.purpose）', text: this.purpose })
        .onChange((v: string): void => { this.purpose = v; })

      Flex({ wrap: FlexWrap.Wrap, justifyContent: FlexAlign.SpaceBetween, alignItems: ItemAlign.Center }) {
        Text(`已添加 ${this.entries.length}/${LINEUP_MAX} 张${this.groupId.length > 0 ? ' · 组号 ' + this.groupId : ''}`)
          .fontSize(11).fontColor(Theme.TEXT_SECONDARY).margin({ right: 8, bottom: 6 })
        ForEach(LINEUP_MODES, (m: LayoutModeTab) => {
          Text(m.label).fontSize(10)
            .fontColor(this.layoutMode === m.key ? '#FFFFFF' : Theme.TEXT_PRIMARY)
            .backgroundColor(this.layoutMode === m.key ? Theme.QUANTUM_BLUE : Theme.GLASS_STRONG)
            .padding({ left: 8, right: 8, top: 5, bottom: 5 }).borderRadius(8)
            .margin({ right: 6, bottom: 6 })
            .onClick((): void => { this.setLayoutMode(m.key); })
        }, (m: LayoutModeTab) => m.key)
      }.width('100%')

      Text(lineupSummary(this.labels())).fontSize(10).fontColor(Theme.TEXT_TERTIARY).width('100%')

      Column({ space: 4 }) {
        Text('列队布局预览（网格/横排 · 编号与标签）').fontSize(11).fontWeight(FontWeight.Medium)
          .fontColor(Theme.TEXT_PRIMARY).width('100%')
        Canvas(this.ctx)
          .width(LINEUP_PREVIEW_W).height(LINEUP_PREVIEW_H)
          .backgroundColor('#F8FAFC').borderRadius(8)
          .border({ width: 1, color: Theme.GLASS_BORDER })
          .onReady((): void => {
            this.canvasReady = true;
            this.redrawPreview();
          })
      }.width('100%').alignItems(HorizontalAlign.Center)

      ForEach(this.entries, (e: LineupEntry, idx: number) => {
        this.EntryRow(e, idx)
      }, (e: LineupEntry, idx: number): string => `${e.key}_${e.label}_${e.markedTarget}_${e.statusText}_${idx}`)

      if (this.entries.length > 0) {
        Text(`当前记录：${lineupSummary(this.labels())}${this.targetPosition() > 0 ? ` · 目标位置已记录在 meta（${this.targetPosition()}号）` : ''}`)
          .fontSize(10).fontColor(Theme.TEXT_SECONDARY).width('100%')
      }

      Button(this.uploading ? (this.progressText.length > 0 ? this.progressText : '上传中…') : '保存列队记录并上传（kind=portrait）')
        .width('100%').height(46).type(ButtonType.Capsule)
        .backgroundColor(Theme.ACCENT_PURPLE).fontColor('#FFFFFF').fontSize(12)
        .enabled(!this.uploading && !this.adding && this.entries.length >= LINEUP_MIN)
        .onClick((): void => { void this.uploadLineup(); })

      Text(`上传元数据：meta.lineup={group_id, position, label, total, purpose, file_name, sha256, marked_target, group_created_at}；需至少 ${LINEUP_MIN} 张、最多 ${LINEUP_MAX} 张，编号 1..N 顺序一致。`)
        .fontSize(9).fontColor(Theme.TEXT_TERTIARY).width('100%')

      if (this.notice.length > 0) {
        Text(this.notice).fontSize(11).fontColor(Theme.TEXT_SECONDARY).width('100%')
      }
      if (this.error.length > 0) {
        Text(this.error).fontSize(11).fontColor(Theme.ERROR).width('100%').padding(8)
          .backgroundColor('rgba(239,68,68,0.06)').borderRadius(8)
      }
      if (this.resultText.length > 0) {
        Text(this.resultText)
          .fontSize(11)
          .fontColor(this.resultOk ? Theme.SUCCESS : (this.resultWarn ? Theme.WARNING : Theme.ERROR))
          .width('100%').padding(8).backgroundColor(Theme.GLASS_CARD).borderRadius(10)
      }
      Text('说明：本工具仅规范采集与记录映射（编号/标签/SHA256/顺序/时间），不做人脸识别、特征提取或自动比对。')
        .fontSize(9).fontColor(Theme.TEXT_TERTIARY).width('100%')
    }
    .width('100%').padding(12)
  }
}
