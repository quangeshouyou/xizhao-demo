// 现场照相：系统拍照/相册选图（真实 URI）→ 沙箱持久化 → SHA256/大小 →
// 解码降采样真实像素计算亮度与清晰度（拉普拉斯方差）→ 质量建议 → 选类别/标题 →
// 上传 capture/save（失败/离线入 SyncQueue capture）。
import { common } from '@kit.AbilityKit';
import { promptAction } from '@kit.ArkUI';
import { Theme } from '../theme/Theme';
import { sensorSnapshot } from '../common/SensorSnapshot';
import { stepReporter, refs1 } from '../common/StepReporter';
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
  PhotoTemplateDef,
  TemplateProgressRow,
  buildWatermarkText,
  computeTemplateProgress,
  formatBytes,
  formatDateTime,
  nextMissingRow,
  templateMissingText,
  templateProgressText
} from './CapturePure';

const CAPTURE_TYPES: string[] = ['方位照', '概貌照', '中心照', '细目照', '物证', '人像', '车辆', '文书', '其他'];

function kindForCaptureType(t: string): string {
  if (t === '物证') {
    return 'evidence';
  }
  if (t === '人像') {
    return 'portrait';
  }
  if (t === '车辆') {
    return 'vehicle';
  }
  if (t === '文书') {
    return 'document';
  }
  return 'photo';
}

@Component
export struct PhotoTool {
  @Prop caseId: string = '';
  @Prop caseLabel: string = '';
  @Prop deviceName: string = '';
  onDone: () => void = (): void => {};
  @State private path: string = '';
  @State private mime: string = '';
  @State private fileSize: number = 0;
  @State private sha: string = '';
  @State private captureType: string = '方位照';
  @State private title: string = '';
  @State private quality: ImageQualityResult | null = null;
  @State private qualityBusy: boolean = false;
  @State private notice: string = '';
  @State private error: string = '';
  @State private uploading: boolean = false;
  @State private resultText: string = '';
  @State private resultOk: boolean = false;
  @State private resultWarn: boolean = false;
  @State private gpsText: string = '';
  @State private orientText: string = '';
  @State private tplName: string = '';
  @State private tplProgress: string = '';
  @State private tplMissing: string = '';
  @State private tplRecommend: string = '';
  @State private recommendedType: string = '';
  private userPickedType: boolean = false;
  private ctxReady: boolean = false;

  aboutToAppear(): void {
    void this.refreshTemplateGuide();
  }

  /** 读取组照模板 + 本地 count 进度 → 提示当前缺哪类并推荐下一目标 */
  private async refreshTemplateGuide(): Promise<void> {
    try {
      if (!(await this.ensureReady())) {
        return;
      }
      const res = await captureService.fetchTemplates(this.caseId, false);
      const tpl: PhotoTemplateDef = res.templates[0];
      this.tplName = `${tpl.name} · ${res.source}`;
      const rows: TemplateProgressRow[] = computeTemplateProgress(tpl, captureService.captureTypeCounts(this.caseId));
      this.tplProgress = templateProgressText(rows);
      this.tplMissing = templateMissingText(rows);
      const next: TemplateProgressRow | null = nextMissingRow(rows);
      if (next !== null) {
        this.recommendedType = next.captureType;
        this.tplRecommend = `建议下一目标：${next.captureType}（还差 ${next.missing} 张）· ${next.hint}`;
        if (!this.userPickedType) {
          this.captureType = next.captureType;
        }
      } else {
        this.recommendedType = '';
        this.tplRecommend = '组照目标已满足，可按需补拍';
      }
    } catch (e) { /* 引导失败不阻塞拍照 */ }
  }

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

  private async afterPick(r: MediaPickResult): Promise<void> {
    if (r.cancelled) {
      if (r.message.length > 0) {
        this.error = r.message;
      }
      return;
    }
    this.error = '';
    this.resultText = '';
    this.path = r.path;
    this.mime = r.mime;
    this.fileSize = r.size;
    this.sha = '';
    this.quality = null;
    this.qualityBusy = true;
    this.notice = '已导入本地，正在计算 SHA256 与图像质量…';
    const pickedPath: string = r.path;
    try {
      const sha: string = await captureService.sha256File(r.path);
      if (this.path !== pickedPath) { return; }
      this.sha = sha;
    } catch (e) {
      if (this.path !== pickedPath) { return; }
      this.notice = 'SHA256 计算失败，将在上传时重试';
    }
    try {
      const q: ImageQualityResult = await captureService.analyzeImageQuality(r.path);
      if (this.path !== pickedPath) { return; }
      this.quality = q;
      if (q.ok) {
        this.notice = `文件 ${formatBytes(this.fileSize)} · SHA256 已计算 · 质量分析完成`;
      } else {
        this.notice = `文件 ${formatBytes(this.fileSize)} · 质量分析失败：${q.error}`;
      }
    } catch (e) {
      if (this.path !== pickedPath) { return; }
      this.quality = null;
      this.notice = `质量分析异常：${JSON.stringify(e)}`;
    }
    this.qualityBusy = false;
    if (this.title.trim().length === 0) {
      this.title = `${this.captureType} ${formatDateTime(Date.now())}`;
    }
    // 非阻塞补充 GPS/朝向（未授权返回 null 不阻塞采集）
    void this.refreshEnvironment();
    const dcap: Record<string, Object> = {};
    dcap['type'] = this.captureType;
    dcap['bytes'] = this.fileSize;
    stepReporter.step('photo', 'captured', this.caseId, this.caseLabel, 'ok', dcap,
      refs1('captureRef', captureService.fileNameOf(this.path)));
  }

  private async refreshEnvironment(): Promise<void> {
    try {
      void sensorSnapshot.refresh();
    } catch (e) { /* 传感器不可用不影响拍照 */ }
    try {
      const gps: GpsInfo | null = await captureService.getLocation();
      if (gps !== null) {
        this.gpsText = `GPS ${gps.lat.toFixed(6)}, ${gps.lng.toFixed(6)} (±${Math.round(gps.acc)}m)`;
      } else {
        this.gpsText = `GPS：${captureService.getLocationStatus()}`;
      }
    } catch (e) {
      this.gpsText = 'GPS：获取失败';
    }
    try {
      const ori: OrientationInfo | null = await captureService.getOrientation();
      if (ori !== null) {
        this.orientText = `方位 ${ori.azimuth.toFixed(1)}° 俯仰 ${ori.pitch.toFixed(1)}° 横滚 ${ori.roll.toFixed(1)}°`;
      } else {
        this.orientText = `朝向：${captureService.getOrientationStatus()}`;
      }
    } catch (e) {
      this.orientText = '朝向：不可用';
    }
  }

  private async takePhoto(): Promise<void> {
    if (!(await this.ensureReady())) {
      return;
    }
    this.error = '';
    this.notice = '正在打开系统相机…';
    const r: MediaPickResult = await captureService.capturePhotoByCamera();
    await this.afterPick(r);
  }

  private async pickPhoto(): Promise<void> {
    if (!(await this.ensureReady())) {
      return;
    }
    this.error = '';
    this.notice = '请选择照片…';
    const r: MediaPickResult = await captureService.pickImageFromGallery();
    await this.afterPick(r);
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
      this.error = '请先拍照或选择照片';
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
    const title: string = this.title.trim().length > 0 ? this.title.trim() : `${this.captureType} ${formatDateTime(now)}`;
    const device: string = this.deviceName.length > 0 ? this.deviceName : captureService.getDeviceModel();
    const wm: string = buildWatermarkText(this.caseLabel.length > 0 ? this.caseLabel : this.caseId, title,
      formatDateTime(now), device);
    const meta: Record<string, Object> = {
      'capture_type': this.captureType,
      'watermark_text': wm,
      'device': device,
      'source': 'harmony'
    };
    captureService.applyTimeMeta(meta);
    if (this.quality !== null && this.quality.ok) {
      meta['brightness'] = this.quality.brightness;
      meta['sharpness'] = this.quality.sharpness;
      meta['width'] = this.quality.width;
      meta['height'] = this.quality.height;
      meta['quality_warnings'] = this.quality.warnings;
    } else if (this.quality !== null) {
      meta['quality_error'] = this.quality.error;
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
    const req: CaptureUploadReq = {
      caseId: this.caseId.trim(),
      kind: kindForCaptureType(this.captureType),
      title: title,
      localPath: this.path,
      mime: this.mime.length > 0 ? this.mime : captureService.mimeOfFile(this.path),
      fileName: captureService.fileNameOf(this.path),
      meta: meta,
      sha256: this.sha,
      clientId: `cap_${now}_${Math.floor(Math.random() * 1000000)}`
    };
    this.notice = `正在上传（${formatBytes(this.fileSize)}）…`;
    const rcap: Record<string, string> = {};
    rcap['taskId'] = req.clientId;
    stepReporter.step('photo', 'upload_started', this.caseId, this.caseLabel, 'started', undefined, rcap);
    try {
      const r: CaptureUploadResult = await captureService.uploadCapture(req);
      this.resultOk = r.ok;
      this.resultWarn = !r.ok && r.queued;
      const rref: Record<string, string> = {};
      if (r.captureId.length > 0) { rref['captureId'] = r.captureId; } else { rref['taskId'] = req.clientId; }
      if (r.evidenceId.length > 0) { rref['evidenceRef'] = r.evidenceId; }
      const dup: Record<string, Object> = {};
      dup['type'] = this.captureType;
      dup['status'] = r.status;
      stepReporter.step('photo', 'uploaded', this.caseId, this.caseLabel,
        r.ok ? 'ok' : (r.queued ? 'queued' : 'failed'), dup, rref);
      if (r.ok) {
        const parts: string[] = [];
        if (r.code.length > 0) {
          parts.push(`编号 ${r.code}`);
        }
        if (r.evidenceId.length > 0) {
          parts.push(`证物 ${r.evidenceId}`);
        }
        if (r.captureId.length > 0) {
          parts.push(`采集 ${r.captureId}`);
        }
        this.resultText = `上传成功${parts.length > 0 ? '：' + parts.join(' · ') : ''}${r.message.length > 0 ? '（' + r.message + '）' : ''}`;
        this.notice = `上传成功 · SHA256 ${r.sha256.substring(0, 12)}…`;
        promptAction.showToast({ message: '照片已上传到犀照' });
      } else if (r.queued) {
        this.resultText = r.status === 'failed_manual'
          ? `需人工处理：${r.message}` : `待同步：${r.message}`;
        this.notice = r.status === 'failed_manual' ? '服务端拒绝，已存为需人工处理' : '已加入待同步队列，联网后自动上传';
        promptAction.showToast({ message: r.status === 'failed_manual' ? '上传被拒绝，已存为需人工处理' : '已加入待同步队列' });
      } else {
        this.resultText = `失败：${r.message}`;
        this.notice = '上传失败';
        promptAction.showToast({ message: `上传失败：${r.message}` });
      }
    } catch (e) {
      this.resultOk = false;
      this.resultWarn = false;
      this.resultText = `上传异常：${JSON.stringify(e)}`;
      this.error = this.resultText;
      stepReporter.step('photo', 'uploaded', this.caseId, this.caseLabel, 'failed', undefined, rcap);
    } finally {
      this.uploading = false;
    }
    void this.refreshTemplateGuide();
  }

  private resetShot(): void {
    this.path = '';
    this.mime = '';
    this.fileSize = 0;
    this.sha = '';
    this.quality = null;
    this.qualityBusy = false;
    this.resultText = '';
    this.notice = '';
    this.error = '';
  }

  @Builder
  QualityBox() {
    Column({ space: 4 }) {
      if (this.qualityBusy) {
        Row({ space: 6 }) {
          LoadingProgress().width(16).height(16)
          Text('正在解码并计算亮度/清晰度…').fontSize(11).fontColor(Theme.TEXT_SECONDARY)
        }.width('100%')
      } else if (this.quality !== null) {
        if (this.quality.ok) {
          Text('质量分析（真实像素）').fontSize(11).fontWeight(FontWeight.Medium).fontColor(Theme.TEXT_PRIMARY)
          Text(this.quality.summary).fontSize(12).fontColor(Theme.TEXT_SECONDARY).width('100%')
          Text(`原始尺寸 ${this.quality.width}×${this.quality.height} · 拉普拉斯方差越高越清晰`).fontSize(9).fontColor(Theme.TEXT_TERTIARY).width('100%')
          if (this.quality.warnings.length > 0) {
            ForEach(this.quality.warnings, (w: string) => {
              Text(`⚠ ${w}`).fontSize(11).fontColor(Theme.WARNING).width('100%')
                .maxLines(1).textOverflow({ overflow: TextOverflow.Ellipsis })
            }, (w: string, i: number): string => `${i}_${w}`)
          } else {
            Text('✓ 亮度与清晰度正常').fontSize(11).fontColor(Theme.SUCCESS).width('100%')
          }
        } else {
          Text(`质量分析失败：${this.quality.error}`).fontSize(11).fontColor(Theme.ERROR).width('100%')
        }
      }
    }
    .width('100%').padding(10).backgroundColor(Theme.GLASS_CARD).borderRadius(12)
    .border({ width: 1, color: Theme.GLASS_BORDER })
  }

  @Builder
  TypeChips() {
    Flex({ wrap: FlexWrap.Wrap, alignItems: ItemAlign.Center }) {
      ForEach(CAPTURE_TYPES, (t: string) => {
        Text(this.recommendedType === t ? `${t}·推荐` : t)
          .fontSize(11)
          .fontColor(this.captureType === t ? '#FFFFFF' : Theme.TEXT_PRIMARY)
          .backgroundColor(this.captureType === t ? Theme.QUANTUM_BLUE
            : (this.recommendedType === t ? 'rgba(245,158,11,0.16)' : Theme.GLASS_STRONG))
          .padding({ left: 10, right: 10, top: 6, bottom: 6 })
          .borderRadius(10)
          .margin({ right: 6, bottom: 6 })
          .onClick((): void => {
            this.captureType = t;
            this.userPickedType = true;
          })
      }, (t: string) => t)
    }
    .padding({ top: 2, bottom: 2 })
    .width('100%')
  }

  build() {
    Column({ space: 10 }) {
      Row({ space: 8 }) {
        Text('现场照相').fontSize(18).fontWeight(FontWeight.Bold).fontColor(Theme.TEXT_PRIMARY).layoutWeight(1)
        Text('返回采集中心').fontSize(11).fontColor(Theme.QUANTUM_BLUE).onClick((): void => { this.onDone(); })
      }.width('100%')

      Text(this.caseId.length > 0 ? `关联案件：${this.caseLabel.length > 0 ? this.caseLabel : this.caseId}` : '未选择案件：请返回采集中心顶部选择案件')
        .fontSize(11).fontColor(this.caseId.length > 0 ? Theme.TEXT_SECONDARY : Theme.WARNING).width('100%')

      if (this.tplProgress.length > 0) {
        Column({ space: 3 }) {
          Text(`现场照相组照引导 · ${this.tplName}`).fontSize(11).fontWeight(FontWeight.Medium)
            .fontColor(Theme.TEXT_PRIMARY).width('100%')
          Text(`本机进度：${this.tplProgress}`).fontSize(10).fontColor(Theme.TEXT_SECONDARY).width('100%')
          Text(this.tplMissing).fontSize(10)
            .fontColor(this.tplMissing.indexOf('还缺') >= 0 ? Theme.WARNING : Theme.SUCCESS).width('100%')
          if (this.tplRecommend.length > 0) {
            Text(this.tplRecommend).fontSize(10).fontColor(Theme.QUANTUM_BLUE).width('100%')
          }
        }
        .width('100%').padding(8).backgroundColor(Theme.GLASS_CARD).borderRadius(10)
        .border({ width: 1, color: Theme.GLASS_BORDER })
      }

      Row({ space: 8 }) {
        Button('系统相机拍照').layoutWeight(1).height(48).type(ButtonType.Capsule)
          .backgroundColor(Theme.QUANTUM_BLUE).fontColor('#FFFFFF').fontSize(12)
          .onClick((): void => { void this.takePhoto(); })
        Button('相册选择照片').layoutWeight(1).height(48).type(ButtonType.Capsule)
          .backgroundColor(Theme.GLASS_STRONG).fontColor(Theme.TEXT_PRIMARY).fontSize(12)
          .onClick((): void => { void this.pickPhoto(); })
      }.width('100%')

      if (this.path.length > 0) {
        Image(this.previewUri())
          .width('100%').height(240).objectFit(ImageFit.Contain)
          .backgroundColor('#0B1220').borderRadius(12)
        Text(`${this.mime} · ${formatBytes(this.fileSize)}${this.sha.length > 0 ? ' · SHA256 ' + this.sha.substring(0, 16) + '…' : ''}`)
          .fontSize(10).fontColor(Theme.TEXT_TERTIARY).width('100%')
        this.QualityBox()
        Row({ space: 8 }) {
          Text('类别').fontSize(12).fontColor(Theme.TEXT_SECONDARY)
          Text('重新拍摄/选择').fontSize(11).fontColor(Theme.QUANTUM_BLUE)
            .onClick((): void => { this.resetShot(); })
        }.width('100%')
        this.TypeChips()
        TextInput({ placeholder: '标题（必填），例如 客厅东侧方位照', text: this.title })
          .onChange((v: string): void => { this.title = v; })
        if (this.gpsText.length > 0 || this.orientText.length > 0) {
          Text(`${this.gpsText}${this.orientText.length > 0 ? ' · ' + this.orientText : ''}`)
            .fontSize(10).fontColor(Theme.TEXT_TERTIARY).width('100%')
        }
        Text('保存元数据将写入水印：案件 / 标题 / 时间 / 设备')
          .fontSize(9).fontColor(Theme.TEXT_TERTIARY).width('100%')
        Button(this.uploading ? '上传中…' : `保存并上传（${this.captureType}）`)
          .width('100%').height(48).type(ButtonType.Capsule)
          .accessibilityText('保存并上传照片')
          .backgroundColor(Theme.ACCENT_PURPLE).fontColor('#FFFFFF')
          .enabled(!this.uploading && !this.qualityBusy)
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
