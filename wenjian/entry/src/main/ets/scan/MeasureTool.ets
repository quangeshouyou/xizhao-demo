// 标尺测量：选择照片 → 输入已知参照物长度(cm)并点选参照物两端（标定）→
// 点选待测两点（可多段累计）→ 按像素比例真实计算 cm = dist_px × known_cm / ref_px →
// 保存像素坐标与结果到 meta.measured，作为 footprint/evidence 上传。
import { common } from '@kit.AbilityKit';
import { promptAction } from '@kit.ArkUI';
import { Theme } from '../theme/Theme';
import { sensorSnapshot } from '../common/SensorSnapshot';
import { stepReporter } from '../common/StepReporter';
import {
  CaptureUploadReq,
  CaptureUploadResult,
  MediaPickResult,
  UploadResultView,
  buildCaptureMeta,
  describeUploadResult,
  genClientId,
  captureService
} from './CaptureService';
import {
  Point2,
  distPx,
  formatBytes,
  formatDateTime,
  measureDistanceCm
} from './CapturePure';

interface Segment {
  a: Point2;
  b: Point2;
}

interface LineView {
  key: string;
  x1: number;
  y1: number;
  x2: number;
  y2: number;
  color: string;
  width: number;
}

interface DotView {
  key: string;
  x: number;
  y: number;
  color: string;
}

@Component
export struct MeasureTool {
  @Prop caseId: string = '';
  @Prop caseLabel: string = '';
  @Prop deviceName: string = '';
  onDone: () => void = (): void => {};
  @State private path: string = '';
  @State private mime: string = '';
  @State private fileSize: number = 0;
  @State private sha: string = '';
  @State private imgW: number = 0;
  @State private imgH: number = 0;
  @State private boxW: number = 1;
  @State private boxH: number = 1;
  @State private step: string = 'ref';
  @State private refPoints: Point2[] = [];
  @State private pending: Point2 | null = null;
  @State private segments: Segment[] = [];
  @State private knownText: string = '10';
  @State private measureKind: string = '足迹';
  @State private title: string = '';
  @State private notice: string = '';
  @State private error: string = '';
  @State private uploading: boolean = false;
  @State private resultText: string = '';
  @State private resultOk: boolean = false;
  @State private resultWarn: boolean = false;
  private ctxReady: boolean = false;

  private async ensureReady(): Promise<boolean> {
    if (this.ctxReady) {
      return true;
    }
    try {
      const ctx: common.UIAbilityContext = getContext(this) as common.UIAbilityContext;
      await captureService.ensureInit(ctx);
      this.ctxReady = true;
      return true;
    } catch (e) {
      this.error = `初始化采集服务失败：${JSON.stringify(e)}`;
      return false;
    }
  }

  private previewUri(): string {
    if (this.path.length === 0) {
      return '';
    }
    return this.path.startsWith('file://') ? this.path : `file://${this.path}`;
  }

  private knownCm(): number {
    const v: number = Number(this.knownText.trim());
    return (!isNaN(v) && isFinite(v) && v > 0) ? v : 0;
  }

  private refPx(): number {
    if (this.refPoints.length < 2) {
      return 0;
    }
    return distPx(this.refPoints[0], this.refPoints[1]);
  }

  private dispScale(): number {
    if (this.imgW <= 0 || this.imgH <= 0 || this.boxW <= 1 || this.boxH <= 1) {
      return 0;
    }
    return Math.min(this.boxW / this.imgW, this.boxH / this.imgH);
  }

  private offX(): number {
    const s: number = this.dispScale();
    return s > 0 ? (this.boxW - this.imgW * s) / 2 : 0;
  }

  private offY(): number {
    const s: number = this.dispScale();
    return s > 0 ? (this.boxH - this.imgH * s) / 2 : 0;
  }

  private toScreenX(px: number): number {
    return this.offX() + px * this.dispScale();
  }

  private toScreenY(py: number): number {
    return this.offY() + py * this.dispScale();
  }

  private async pickImage(): Promise<void> {
    if (!(await this.ensureReady())) {
      return;
    }
    this.error = '';
    const r: MediaPickResult = await captureService.pickImageFromGallery();
    await this.applyPicked(r);
  }

  /** 现场拍照入口：调用系统相机拍照后复用同一载入流程（失败显示 message） */
  private async pickImageByCamera(): Promise<void> {
    if (!(await this.ensureReady())) {
      return;
    }
    this.error = '';
    const r: MediaPickResult = await captureService.capturePhotoByCamera();
    await this.applyPicked(r);
  }

  private async applyPicked(r: MediaPickResult): Promise<void> {
    if (r.cancelled) {
      if (r.message.length > 0) {
        this.error = r.message;
      }
      return;
    }
    this.path = r.path;
    this.mime = r.mime;
    this.fileSize = r.size;
    this.sha = '';
    this.refPoints = [];
    this.pending = null;
    this.segments = [];
    this.step = 'ref';
    this.resultText = '';
    this.notice = '正在读取图像尺寸与 SHA256…';
    try {
      this.sha = await captureService.sha256File(r.path);
    } catch (e) {
      this.sha = '';
    }
    const dims: number[] = await captureService.imageDimensions(r.path);
    this.imgW = dims[0];
    this.imgH = dims[1];
    if (this.imgW <= 0 || this.imgH <= 0) {
      this.error = '图像尺寸读取失败，无法进行像素标定';
      return;
    }
    if (this.title.trim().length === 0) {
      this.title = `标尺测量 ${formatDateTime(Date.now())}`;
    }
    try {
      void sensorSnapshot.refresh();
    } catch (e) { /* 传感器不可用不影响测量 */ }
    this.notice = `已载入 ${this.imgW}×${this.imgH} · ${formatBytes(this.fileSize)} · 第一步：点选参照物两端`;
  }

  private onCanvasClick(e: ClickEvent): void {
    if (this.path.length === 0 || this.imgW <= 0) {
      return;
    }
    const s: number = this.dispScale();
    if (s <= 0) {
      return;
    }
    const ix: number = (e.x - this.offX()) / s;
    const iy: number = (e.y - this.offY()) / s;
    if (ix < 0 || iy < 0 || ix > this.imgW || iy > this.imgH) {
      return;
    }
    const p: Point2 = { x: Math.round(ix * 10) / 10, y: Math.round(iy * 10) / 10 };
    if (this.step === 'ref') {
      if (this.refPoints.length >= 2) {
        this.refPoints = [p];
        this.segments = [];
        this.pending = null;
        this.notice = '已重新点选参照物第 1 点，请点击第 2 点';
        return;
      }
      this.refPoints = this.refPoints.concat([p]);
      if (this.refPoints.length === 2) {
        const px: number = this.refPx();
        this.step = 'measure';
        this.notice = `标定完成：参照物 ${px.toFixed(1)} px = ${this.knownCm()} cm；请点选待测两点`;
      } else {
        this.notice = '请继续点选参照物另一端';
      }
      return;
    }
    if (this.pending === null) {
      this.pending = p;
      this.notice = '已选待测第 1 点，请点击第 2 点';
    } else {
      const a: Point2 = this.pending;
      const b: Point2 = p;
      if (distPx(a, b) < 2) {
        this.error = '两点距离过近，请重新点选';
        return;
      }
      this.error = '';
      this.segments = this.segments.concat([{ a: a, b: b }]);
      this.pending = null;
      const cm: number = measureDistanceCm(a, b, this.refPx(), this.knownCm());
      this.notice = `已添加测量段：${cm.toFixed(2)} cm（可继续点选下一段）`;
    }
  }

  private clearAll(): void {
    this.refPoints = [];
    this.pending = null;
    this.segments = [];
    this.step = 'ref';
    this.notice = '已清空标定与测量点';
    this.error = '';
  }

  private segmentCm(s: Segment): number {
    return measureDistanceCm(s.a, s.b, this.refPx(), this.knownCm());
  }

  private totalCm(): number {
    let sum: number = 0;
    for (const s of this.segments) {
      sum += this.segmentCm(s);
    }
    return Math.round(sum * 100) / 100;
  }

  private segmentNote(idx: number): string {
    if (idx < 0 || idx >= this.segments.length) {
      return '';
    }
    const s: Segment = this.segments[idx];
    const px: number = distPx(s.a, s.b);
    const cm: number = this.segmentCm(s);
    return `第 ${idx + 1} 段：${px.toFixed(1)} px → ${cm.toFixed(2)} cm（(${s.a.x},${s.a.y}) → (${s.b.x},${s.b.y})）`;
  }

  private lineViews(): LineView[] {
    const out: LineView[] = [];
    if (this.refPoints.length === 2) {
      const a: Point2 = this.refPoints[0];
      const b: Point2 = this.refPoints[1];
      out.push({
        key: 'ref', x1: this.toScreenX(a.x), y1: this.toScreenY(a.y),
        x2: this.toScreenX(b.x), y2: this.toScreenY(b.y), color: '#2F6BFF', width: 3
      });
    }
    for (let i: number = 0; i < this.segments.length; i++) {
      const s: Segment = this.segments[i];
      out.push({
        key: `seg_${i}`, x1: this.toScreenX(s.a.x), y1: this.toScreenY(s.a.y),
        x2: this.toScreenX(s.b.x), y2: this.toScreenY(s.b.y), color: '#F59E0B', width: 2
      });
    }
    if (this.pending !== null && this.refPoints.length > 0) {
      // 预留：仅显示 pending 点（无悬停线）
    }
    return out;
  }

  private dotViews(): DotView[] {
    const out: DotView[] = [];
    for (let i: number = 0; i < this.refPoints.length; i++) {
      const p: Point2 = this.refPoints[i];
      out.push({ key: `ref_${i}`, x: this.toScreenX(p.x), y: this.toScreenY(p.y), color: '#2F6BFF' });
    }
    for (let i: number = 0; i < this.segments.length; i++) {
      const s: Segment = this.segments[i];
      out.push({ key: `sa_${i}`, x: this.toScreenX(s.a.x), y: this.toScreenY(s.a.y), color: '#F59E0B' });
      out.push({ key: `sb_${i}`, x: this.toScreenX(s.b.x), y: this.toScreenY(s.b.y), color: '#F59E0B' });
    }
    if (this.pending !== null) {
      out.push({ key: 'pending', x: this.toScreenX(this.pending.x), y: this.toScreenY(this.pending.y), color: '#EF4444' });
    }
    return out;
  }

  private async upload(): Promise<void> {
    if (this.uploading) {
      return;
    }
    if (!(await this.ensureReady())) {
      return;
    }
    if (this.caseId.trim().length === 0) {
      this.error = '请先在顶部选择关联案件';
      return;
    }
    if (this.path.length === 0) {
      this.error = '请先选择一张照片';
      return;
    }
    const ref: number = this.refPx();
    const known: number = this.knownCm();
    if (ref <= 0 || known <= 0) {
      this.error = '请先完成参照物两点标定并输入正确的参照物长度（cm）';
      return;
    }
    if (this.segments.length === 0) {
      this.error = '请至少点选一组待测两点';
      return;
    }
    if (this.sha.length !== 64) {
      try {
        this.sha = await captureService.sha256File(this.path);
      } catch (e) {
        this.error = `SHA256 计算失败：${JSON.stringify(e)}`;
        return;
      }
    }
    this.uploading = true;
    this.error = '';
    this.resultText = '';
    const now: number = Date.now();
    const title: string = this.title.trim().length > 0 ? this.title.trim() : `标尺测量 ${formatDateTime(now)}`;
    const kind: string = this.measureKind === '足迹' ? 'footprint' : 'evidence';
    const measured: Record<string, Object>[] = [];
    const refRec: Record<string, Object> = {
      'label': '参照物',
      'length_cm': known,
      'note': `ref_px=${ref.toFixed(2)}; p1=(${this.refPoints[0].x},${this.refPoints[0].y}); p2=(${this.refPoints[1].x},${this.refPoints[1].y})`
    };
    measured.push(refRec);
    for (let i: number = 0; i < this.segments.length; i++) {
      const s: Segment = this.segments[i];
      const px: number = distPx(s.a, s.b);
      const cm: number = measureDistanceCm(s.a, s.b, ref, known);
      const rec: Record<string, Object> = {
        'label': `测量${i + 1}（${this.measureKind}）`,
        'length_cm': cm,
        'note': `px_dist=${px.toFixed(2)}; p1=(${s.a.x},${s.a.y}); p2=(${s.b.x},${s.b.y})`
      };
      measured.push(rec);
    }
    const refPts: Record<string, Object>[] = [];
    for (const p of this.refPoints) {
      refPts.push({ 'x': p.x, 'y': p.y });
    }
    const calibration: Record<string, Object> = {
      'ref_px': Math.round(ref * 100) / 100,
      'known_cm': known,
      'cm_per_px': Math.round((known / ref) * 100000) / 100000,
      'ref_points': refPts,
      'image_width': this.imgW,
      'image_height': this.imgH
    };
    const extra: Record<string, Object> = {
      'measured': measured,
      'calibration': calibration,
      'measured_total_cm': this.totalCm(),
      'width': this.imgW,
      'height': this.imgH
    };
    const meta: Record<string, Object> = buildCaptureMeta(
      this.caseId, this.caseLabel, this.deviceName, title, '标尺测量', now, extra);
    const req: CaptureUploadReq = {
      caseId: this.caseId.trim(),
      kind: kind,
      title: title,
      localPath: this.path,
      mime: this.mime.length > 0 ? this.mime : captureService.mimeOfFile(this.path),
      fileName: captureService.fileNameOf(this.path),
      meta: meta,
      sha256: this.sha,
      clientId: genClientId()
    };
    this.notice = `正在上传测量结果（${this.segments.length} 段，合计 ${this.totalCm().toFixed(2)} cm）…`;
    const rcap: Record<string, string> = {};
    rcap['taskId'] = req.clientId;
    const dstart: Record<string, Object> = {};
    dstart['segments'] = this.segments.length;
    dstart['kind'] = this.measureKind;
    stepReporter.step('measure', 'upload_started', this.caseId, this.caseLabel, 'started', dstart, rcap);
    try {
      const r: CaptureUploadResult = await captureService.uploadCapture(req);
      const okText: string = `上传成功：${r.code.length > 0 ? '编号 ' + r.code : (r.captureId.length > 0 ? '采集 ' + r.captureId : '')}` +
        `${r.evidenceId.length > 0 ? ' · 证物 ' + r.evidenceId : ''} · 合计 ${this.totalCm().toFixed(2)} cm`;
      const view: UploadResultView = describeUploadResult(r, okText);
      this.resultOk = view.ok;
      this.resultWarn = view.warn;
      this.resultText = view.text;
      const rref: Record<string, string> = {};
      if (r.captureId.length > 0) { rref['captureId'] = r.captureId; } else { rref['taskId'] = req.clientId; }
      if (r.evidenceId.length > 0) { rref['evidenceRef'] = r.evidenceId; }
      const dm: Record<string, Object> = {};
      dm['segments'] = this.segments.length;
      dm['totalCm'] = Math.round(this.totalCm() * 100) / 100;
      dm['status'] = r.status;
      stepReporter.step('measure', 'uploaded', this.caseId, this.caseLabel,
        r.ok ? 'ok' : (r.queued ? 'queued' : 'failed'), dm, rref);
      if (r.ok) {
        this.notice = '标尺测量结果已上传';
        promptAction.showToast({ message: '测量结果已上传' });
      } else {
        this.notice = view.notice;
        promptAction.showToast({ message: view.toast });
      }
    } catch (e) {
      this.resultOk = false;
      this.resultWarn = false;
      this.resultText = `上传异常：${JSON.stringify(e)}`;
      this.error = this.resultText;
      stepReporter.step('measure', 'uploaded', this.caseId, this.caseLabel, 'failed', undefined, rcap);
    } finally {
      this.uploading = false;
    }
  }

  @Builder
  Overlay() {
    Stack() {
      ForEach(this.lineViews(), (lv: LineView) => {
        Line()
          .width(this.boxW)
          .height(this.boxH)
          .startPoint([lv.x1, lv.y1])
          .endPoint([lv.x2, lv.y2])
          .stroke(lv.color)
          .strokeWidth(lv.width)
          .position({ x: 0, y: 0 })
      }, (lv: LineView) => lv.key)
      ForEach(this.dotViews(), (d: DotView) => {
        Circle()
          .width(12)
          .height(12)
          .fill(d.color)
          .stroke('#FFFFFF')
          .strokeWidth(1.5)
          .position({ x: d.x - 6, y: d.y - 6 })
      }, (d: DotView) => d.key)
    }
    .width('100%')
    .height('100%')
  }

  build() {
    Column({ space: 10 }) {
      Row({ space: 8 }) {
        Text('标尺测量（足迹/痕迹）').fontSize(18).fontWeight(FontWeight.Bold).fontColor(Theme.TEXT_PRIMARY).layoutWeight(1)
        Text('返回采集中心').fontSize(11).fontColor(Theme.QUANTUM_BLUE).onClick((): void => { this.onDone(); })
      }.width('100%')
      Text(this.caseId.length > 0 ? `关联案件：${this.caseLabel.length > 0 ? this.caseLabel : this.caseId}` : '未选择案件：请返回采集中心顶部选择案件')
        .fontSize(11).fontColor(this.caseId.length > 0 ? Theme.TEXT_SECONDARY : Theme.WARNING).width('100%')

      Row({ space: 8 }) {
        Button('现场拍照').layoutWeight(1).height(40).type(ButtonType.Capsule)
          .backgroundColor(Theme.QUANTUM_BLUE).fontColor('#FFFFFF').fontSize(12)
          .accessibilityText('现场拍照作为待测照片')
          .onClick((): void => { void this.pickImageByCamera(); })
        Button('相册选择照片').layoutWeight(1).height(40).type(ButtonType.Capsule)
          .backgroundColor(Theme.GLASS_STRONG).fontColor(Theme.TEXT_PRIMARY).fontSize(12)
          .accessibilityText('从相册选择待测照片')
          .onClick((): void => { void this.pickImage(); })
      }.width('100%')

      if (this.path.length > 0) {
        Stack({ alignContent: Alignment.TopStart }) {
          Image(this.previewUri())
            .width('100%')
            .height(300)
            .objectFit(ImageFit.Contain)
            .backgroundColor('#0B1220')
            .borderRadius(12)
          this.Overlay()
          Column()
            .width('100%')
            .height(300)
            .backgroundColor('rgba(0,0,0,0.001)')
            .onClick((e: ClickEvent): void => { this.onCanvasClick(e); })
        }
        .width('100%')
        .height(300)
        .borderRadius(12)
        .clip(true)
        .onAreaChange((_o: Area, n: Area): void => {
          const w: number = parseFloat(n.width.toString());
          const h: number = parseFloat(n.height.toString());
          if (!isNaN(w) && w > 0) {
            this.boxW = w;
          }
          if (!isNaN(h) && h > 0) {
            this.boxH = h;
          }
        })

        Row({ space: 8 }) {
          Text('参照物实际长度(cm)').fontSize(11).fontColor(Theme.TEXT_SECONDARY)
          TextInput({ placeholder: '如 10', text: this.knownText })
            .type(InputType.Number)
            .width(90).height(36)
            .onChange((v: string): void => { this.knownText = v; })
          Text(this.step === 'ref' ? '① 标定参照物' : '② 点选待测点')
            .fontSize(11).fontColor(this.step === 'ref' ? Theme.QUANTUM_BLUE : Theme.SUCCESS)
        }.width('100%')

        Flex({ wrap: FlexWrap.Wrap, alignItems: ItemAlign.Center }) {
          Text('类型').fontSize(11).fontColor(Theme.TEXT_SECONDARY).margin({ right: 8, bottom: 4 })
          ForEach(['足迹', '痕迹/物证'], (k: string) => {
            Text(k).fontSize(11)
              .fontColor(this.measureKind === k ? '#FFFFFF' : Theme.TEXT_PRIMARY)
              .backgroundColor(this.measureKind === k ? Theme.QUANTUM_BLUE : Theme.GLASS_STRONG)
              .padding({ left: 10, right: 10, top: 5, bottom: 5 }).borderRadius(9)
              .margin({ right: 8, bottom: 4 })
              .onClick((): void => { this.measureKind = k; })
          }, (k: string) => k)
          Text('清空重标').fontSize(11).fontColor(Theme.ERROR).padding({ top: 5, bottom: 5 })
            .margin({ bottom: 4 })
            .onClick((): void => { this.clearAll(); })
        }.width('100%')

        Column({ space: 3 }) {
          Text(`标定：参照物 ${this.refPx() > 0 ? this.refPx().toFixed(1) + ' px' : '未完成'}` +
            `${this.refPx() > 0 && this.knownCm() > 0 ? ' → ' + this.knownCm() + ' cm → ' + (this.knownCm() / this.refPx()).toFixed(5) + ' cm/px' : ''}`)
            .fontSize(11).fontColor(Theme.TEXT_PRIMARY).width('100%')
          if (this.refPoints.length === 2) {
            Text(`参照点像素坐标：(${this.refPoints[0].x},${this.refPoints[0].y}) → (${this.refPoints[1].x},${this.refPoints[1].y})`)
              .fontSize(10).fontColor(Theme.TEXT_TERTIARY).width('100%')
          }
          ForEach(this.segments, (_s: Segment, idx: number) => {
            Text(this.segmentNote(idx)).fontSize(11).fontColor(Theme.TEXT_SECONDARY).width('100%')
              .maxLines(1).textOverflow({ overflow: TextOverflow.Ellipsis })
          }, (_s: Segment, idx: number): string => `seg_${idx}_${this.knownText}_${this.refPoints.length}`)
          if (this.segments.length > 0) {
            Text(`多段累计：${this.totalCm().toFixed(2)} cm（${this.segments.length} 段）`)
              .fontSize(12).fontWeight(FontWeight.Medium).fontColor(Theme.SUCCESS).width('100%')
          }
          if (this.pending !== null) {
            Text(`待测第 1 点：(${this.pending.x},${this.pending.y})，请点击第 2 点`)
              .fontSize(10).fontColor(Theme.WARNING).width('100%')
          }
        }.width('100%').padding(10).backgroundColor(Theme.GLASS_CARD).borderRadius(12)

        TextInput({ placeholder: '标题，例如 客厅足迹测量', text: this.title })
          .onChange((v: string): void => { this.title = v; })
        Button(this.uploading ? '上传中…' : `保存并上传（${this.measureKind}）`)
          .width('100%').height(44).type(ButtonType.Capsule)
          .backgroundColor(Theme.ACCENT_PURPLE).fontColor('#FFFFFF')
          .enabled(!this.uploading)
          .onClick((): void => { void this.upload(); })
      }

      if (this.notice.length > 0) {
        Text(this.notice).fontSize(11).fontColor(Theme.TEXT_SECONDARY).width('100%')
      }
      if (this.error.length > 0) {
        Text(this.error).fontSize(11).fontColor(Theme.ERROR).width('100%')
      }
      if (this.resultText.length > 0) {
        Text(this.resultText)
          .fontSize(11)
          .fontColor(this.resultOk ? Theme.SUCCESS : (this.resultWarn ? Theme.WARNING : Theme.ERROR))
          .width('100%').padding(8).backgroundColor(Theme.GLASS_CARD).borderRadius(10)
      }
    }
    .width('100%').padding(12)
  }
}
