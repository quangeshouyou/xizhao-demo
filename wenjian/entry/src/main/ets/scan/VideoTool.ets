// 视频采集：相册选择/系统录像（真实 URI）→ 拷贝沙箱 → 大小限制 ≤200MB →
// 真实 SHA256 → 媒体元数据读取时长 → 上传 kind=video（file_base64），离线入队。
import { common } from '@kit.AbilityKit';
import { promptAction } from '@kit.ArkUI';
import { Theme } from '../theme/Theme';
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
  buildWatermarkText,
  formatBytes,
  formatDateTime
} from './CapturePure';

const MAX_VIDEO_BYTES: number = 200 * 1024 * 1024;

function durationText(ms: number): string {
  if (!(ms > 0)) {
    return '时长未知';
  }
  const totalSec: number = Math.round(ms / 1000);
  const h: number = Math.floor(totalSec / 3600);
  const m: number = Math.floor((totalSec % 3600) / 60);
  const s: number = totalSec % 60;
  const mm: string = m < 10 ? `0${m}` : `${m}`;
  const ss: string = s < 10 ? `0${s}` : `${s}`;
  return h > 0 ? `${h}:${mm}:${ss}` : `${mm}:${ss}`;
}

@Component
export struct VideoTool {
  @Prop caseId: string = '';
  @Prop caseLabel: string = '';
  @Prop deviceName: string = '';
  onDone: () => void = (): void => {};
  @State private path: string = '';
  @State private mime: string = '';
  @State private fileSize: number = 0;
  @State private sha: string = '';
  @State private durationMs: number = -1;
  @State private durationStr: string = '';
  @State private title: string = '';
  @State private busy: boolean = false;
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

  private async afterPick(r: MediaPickResult): Promise<void> {
    if (r.cancelled) {
      if (r.message.length > 0) {
        this.error = r.message;
      }
      return;
    }
    this.error = '';
    this.resultText = '';
    if (r.size > MAX_VIDEO_BYTES) {
      this.path = '';
      this.fileSize = 0;
      this.error = `视频过大：${formatBytes(r.size)}，超过上限 ${formatBytes(MAX_VIDEO_BYTES)}，请选择更短的视频`;
      return;
    }
    if (r.size <= 0) {
      this.error = '视频文件为空';
      return;
    }
    this.path = r.path;
    this.mime = r.mime;
    this.fileSize = r.size;
    this.sha = '';
    this.durationMs = -1;
    this.durationStr = '';
    this.notice = '正在计算 SHA256 并读取视频时长…';
    try {
      this.sha = await captureService.sha256File(r.path);
    } catch (e) {
      this.error = `SHA256 计算失败：${JSON.stringify(e)}`;
    }
    try {
      this.durationMs = await captureService.videoDurationMs(r.path);
      this.durationStr = durationText(this.durationMs);
    } catch (e) {
      this.durationMs = -1;
      this.durationStr = '时长未知';
    }
    if (this.title.trim().length === 0) {
      this.title = `现场视频 ${formatDateTime(Date.now())}`;
    }
    this.notice = `已导入：${formatBytes(this.fileSize)} · 时长 ${this.durationStr} · 上限 ${formatBytes(MAX_VIDEO_BYTES)}`;
    const dcap: Record<string, Object> = {};
    dcap['bytes'] = this.fileSize;
    dcap['durationMs'] = this.durationMs;
    stepReporter.step('video', 'captured', this.caseId, this.caseLabel, 'ok', dcap,
      refs1('captureRef', captureService.fileNameOf(this.path)));
  }

  private async pickVideo(): Promise<void> {
    if (this.busy) {
      return;
    }
    if (!(await this.ensureReady())) {
      return;
    }
    this.busy = true;
    this.error = '';
    this.notice = '请选择视频…';
    try {
      const r: MediaPickResult = await captureService.pickVideoFromGallery();
      await this.afterPick(r);
    } finally {
      this.busy = false;
    }
  }

  private async recordVideo(): Promise<void> {
    if (this.busy) {
      return;
    }
    if (!(await this.ensureReady())) {
      return;
    }
    this.busy = true;
    this.error = '';
    this.notice = '正在打开系统录像（最长 60 秒）…';
    try {
      const r: MediaPickResult = await captureService.captureVideoByCamera();
      await this.afterPick(r);
    } finally {
      this.busy = false;
    }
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
      this.error = '请先选择或拍摄视频';
      return;
    }
    if (this.fileSize > MAX_VIDEO_BYTES) {
      this.error = `视频超过 ${formatBytes(MAX_VIDEO_BYTES)} 上限`;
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
    const title: string = this.title.trim().length > 0 ? this.title.trim() : `现场视频 ${formatDateTime(now)}`;
    const device: string = this.deviceName.length > 0 ? this.deviceName : captureService.getDeviceModel();
    const meta: Record<string, Object> = {
      'capture_type': '视频',
      'duration_ms': this.durationMs,
      'duration_text': this.durationStr.length > 0 ? this.durationStr : '未知',
      'device': device,
      'watermark_text': buildWatermarkText(this.caseLabel.length > 0 ? this.caseLabel : this.caseId, title, formatDateTime(now), device),
      'source': 'harmony'
    };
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
    const req: CaptureUploadReq = {
      caseId: this.caseId.trim(),
      kind: 'video',
      title: title,
      localPath: this.path,
      mime: this.mime.length > 0 ? this.mime : captureService.mimeOfFile(this.path),
      fileName: captureService.fileNameOf(this.path),
      meta: meta,
      sha256: this.sha,
      clientId: `cap_${now}_${Math.floor(Math.random() * 1000000)}`
    };
    this.notice = `正在上传视频（${formatBytes(this.fileSize)}，较大文件超时会自动入队）…`;
    const rcap: Record<string, string> = {};
    rcap['taskId'] = req.clientId;
    stepReporter.step('video', 'upload_started', this.caseId, this.caseLabel, 'started', undefined, rcap);
    try {
      const r: CaptureUploadResult = await captureService.uploadCapture(req);
      this.resultOk = r.ok;
      this.resultWarn = !r.ok && r.queued;
      const rref: Record<string, string> = {};
      if (r.captureId.length > 0) { rref['captureId'] = r.captureId; } else { rref['taskId'] = req.clientId; }
      if (r.evidenceId.length > 0) { rref['evidenceRef'] = r.evidenceId; }
      const dup: Record<string, Object> = {};
      dup['status'] = r.status;
      dup['bytes'] = r.size;
      stepReporter.step('video', 'uploaded', this.caseId, this.caseLabel,
        r.ok ? 'ok' : (r.queued ? 'queued' : 'failed'), dup, rref);
      if (r.ok) {
        this.resultText = `上传成功：视频 ${formatBytes(r.size)} · 时长 ${this.durationStr}${r.code.length > 0 ? ' · 编号 ' + r.code : ''}；可在犀照做视频分析`;
        this.notice = '视频已上传到犀照，可在桌面端进行视频分析';
        promptAction.showToast({ message: '视频已上传，可在犀照做视频分析' });
      } else if (r.queued) {
        this.resultText = r.status === 'failed_manual' ? `需人工处理：${r.message}` : `待同步：${r.message}`;
        this.notice = r.status === 'failed_manual' ? '服务端拒绝，已存为需人工处理' : '已加入待同步队列（保留本地文件），联网后自动上传，可在犀照做视频分析';
        promptAction.showToast({ message: r.status === 'failed_manual' ? '上传被拒绝，已存为需人工处理' : '已加入待同步队列' });
      } else {
        this.resultText = `失败：${r.message}`;
        promptAction.showToast({ message: `上传失败：${r.message}` });
      }
    } catch (e) {
      this.resultOk = false;
      this.resultWarn = false;
      this.resultText = `上传异常：${JSON.stringify(e)}`;
      this.error = this.resultText;
      stepReporter.step('video', 'uploaded', this.caseId, this.caseLabel, 'failed', undefined, rcap);
    } finally {
      this.uploading = false;
    }
  }

  build() {
    Column({ space: 10 }) {
      Row({ space: 8 }) {
        Text('视频采集').fontSize(18).fontWeight(FontWeight.Bold).fontColor(Theme.TEXT_PRIMARY).layoutWeight(1)
        Text('返回采集中心').fontSize(11).fontColor(Theme.QUANTUM_BLUE).onClick((): void => { this.onDone(); })
      }.width('100%')
      Text(this.caseId.length > 0 ? `关联案件：${this.caseLabel.length > 0 ? this.caseLabel : this.caseId}` : '未选择案件：请返回采集中心顶部选择案件')
        .fontSize(11).fontColor(this.caseId.length > 0 ? Theme.TEXT_SECONDARY : Theme.WARNING).width('100%')

      Row({ space: 8 }) {
        Button(this.busy ? '处理中…' : '系统录像').layoutWeight(1).height(48).type(ButtonType.Capsule)
          .backgroundColor(Theme.QUANTUM_BLUE).fontColor('#FFFFFF').fontSize(12)
          .enabled(!this.busy)
          .onClick((): void => { void this.recordVideo(); })
        Button(this.busy ? '处理中…' : '相册选择视频').layoutWeight(1).height(48).type(ButtonType.Capsule)
          .backgroundColor(Theme.GLASS_STRONG).fontColor(Theme.TEXT_PRIMARY).fontSize(12)
          .enabled(!this.busy)
          .onClick((): void => { void this.pickVideo(); })
      }.width('100%')

      if (this.path.length > 0) {
        Column({ space: 6 }) {
          Text(`🎬 ${captureService.fileNameOf(this.path)}`).fontSize(13).fontWeight(FontWeight.Medium).fontColor(Theme.TEXT_PRIMARY).width('100%')
          Text(`大小 ${formatBytes(this.fileSize)} · 时长 ${this.durationStr} · ${this.mime}`)
            .fontSize(11).fontColor(Theme.TEXT_SECONDARY).width('100%')
          Text(`SHA256 ${this.sha.length > 0 ? this.sha : '计算中/失败'}`).fontSize(9).fontColor(Theme.TEXT_TERTIARY).width('100%')
          if (this.durationMs < 0) {
            Text('未能读取媒体时长（文件仍可上传）').fontSize(10).fontColor(Theme.WARNING).width('100%')
          }
        }
        .width('100%').padding(10).backgroundColor(Theme.GLASS_CARD).borderRadius(12)
        .border({ width: 1, color: Theme.GLASS_BORDER })

        TextInput({ placeholder: '标题，例如 现场全景视频', text: this.title })
          .onChange((v: string): void => { this.title = v; })
        Button(this.uploading ? '上传中…' : '上传视频（kind=video）')
          .width('100%').height(48).type(ButtonType.Capsule)
          .accessibilityText('上传视频')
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
