// 证件/车牌/文书识别：选图/拍照 → 桌面视觉（agentClient.analyzeImage POST /vision/analyze，失败如实提示）
// + 端侧 OCR（CoreVisionKit，离线可用时）→ 文本可手动校正 →
// 本地确定性校验：身份证 18 位校验码、车牌号格式 → 保存上传（kind=document/vehicle，ocr_text 写入 meta）。
import { common } from '@kit.AbilityKit';
import { promptAction } from '@kit.ArkUI';
import { image } from '@kit.ImageKit';
import { textRecognition } from '@kit.CoreVisionKit';
import { Theme } from '../theme/Theme';
import { stepReporter, refs1 } from '../common/StepReporter';
import { agentClient } from '../agent/AgentClient';
import { agentRepo } from '../agent/AgentRepository';
import {
  CaptureUploadReq,
  CaptureUploadResult,
  GpsInfo,
  MediaPickResult,
  OrientationInfo,
  captureService
} from './CaptureService';
import {
  IdCardResult,
  OcrField,
  OcrValueCheck,
  PlateResult,
  allOcrFieldsConfirmed,
  buildOcrFieldsPayload,
  buildWatermarkText,
  extractIdCards,
  extractOcrFields,
  extractPlates,
  formatBytes,
  formatDateTime,
  validateIdCard,
  validateOcrValue,
  validatePlate
} from './CapturePure';

interface OcrFieldEdit {
  key: string;
  label: string;
  value: string;
  valid: boolean;
  reason: string;
  confirmed: boolean;
}

@Component
export struct RecognizeTool {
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
  @State private ocrText: string = '';
  @State private localText: string = '';
  @State private remoteText: string = '';
  @State private localBusy: boolean = false;
  @State private localMsg: string = '';
  @State private remoteBusy: boolean = false;
  @State private remoteMsg: string = '';
  @State private idResults: IdCardResult[] = [];
  @State private plateResults: PlateResult[] = [];
  @State private ocrFields: OcrFieldEdit[] = [];
  @State private saveKind: string = 'document';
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

  private revalidate(text: string): void {
    const ids: string[] = extractIdCards(text);
    const idOut: IdCardResult[] = [];
    for (const id of ids) {
      idOut.push(validateIdCard(id));
    }
    // 若文本整体就是一段 18 位号码（可能提取不到，例如带分隔符），额外尝试整体校验
    const compact: string = text.replace(/\s+/g, '').toUpperCase();
    if (idOut.length === 0 && compact.length === 18) {
      const single: IdCardResult = validateIdCard(compact);
      if (single.reason.indexOf('长度') < 0) {
        idOut.push(single);
      }
    }
    this.idResults = idOut;
    const plates: string[] = extractPlates(text);
    const plateOut: PlateResult[] = [];
    for (const p of plates) {
      plateOut.push(validatePlate(p));
    }
    const compactPlate: string = text.replace(/\s+/g, '').toUpperCase();
    if (plateOut.length === 0 && (compactPlate.length === 7 || compactPlate.length === 8)) {
      const p: PlateResult = validatePlate(compactPlate);
      if (p.valid) {
        plateOut.push(p);
      }
    }
    this.plateResults = plateOut;
    this.rebuildOcrFields(text);
  }

  private rebuildOcrFields(text: string): void {
    const raw: OcrField[] = extractOcrFields(text);
    const out: OcrFieldEdit[] = [];
    for (const f of raw) {
      const val: string = f.normalized.length > 0 ? f.normalized : f.value;
      out.push({
        key: f.key, label: f.label, value: val, valid: f.valid, reason: f.reason, confirmed: false
      });
    }
    this.ocrFields = out;
  }

  private onOcrFieldChange(idx: number, v: string): void {
    if (idx < 0 || idx >= this.ocrFields.length) {
      return;
    }
    const chk: OcrValueCheck = validateOcrValue(this.ocrFields[idx].key, v);
    const next: OcrFieldEdit[] = [];
    for (let i: number = 0; i < this.ocrFields.length; i++) {
      const cur: OcrFieldEdit = this.ocrFields[i];
      if (i === idx) {
        next.push({
          key: cur.key, label: cur.label, value: v, valid: chk.valid,
          reason: chk.reason, confirmed: false
        });
      } else {
        next.push(cur);
      }
    }
    this.ocrFields = next;
  }

  private toggleOcrField(idx: number): void {
    if (idx < 0 || idx >= this.ocrFields.length) {
      return;
    }
    const next: OcrFieldEdit[] = [];
    for (let i: number = 0; i < this.ocrFields.length; i++) {
      const cur: OcrFieldEdit = this.ocrFields[i];
      if (i === idx) {
        next.push({
          key: cur.key, label: cur.label, value: cur.value, valid: cur.valid,
          reason: cur.reason, confirmed: !cur.confirmed
        });
      } else {
        next.push(cur);
      }
    }
    this.ocrFields = next;
  }

  private confirmedFlags(): boolean[] {
    const out: boolean[] = [];
    for (const f of this.ocrFields) {
      out.push(f.confirmed);
    }
    return out;
  }

  private allFieldsConfirmed(): boolean {
    return allOcrFieldsConfirmed(this.ocrFields.length, this.confirmedFlags());
  }

  private unconfirmedCount(): number {
    let n: number = 0;
    for (const f of this.ocrFields) {
      if (!f.confirmed) {
        n++;
      }
    }
    return n;
  }

  private currentOcrPayload(): Record<string, string> {
    const fields: OcrField[] = [];
    const values: string[] = [];
    for (const f of this.ocrFields) {
      fields.push({
        key: f.key, label: f.label, value: f.value, normalized: f.value,
        valid: f.valid, reason: f.reason, needsReview: true
      });
      values.push(f.value);
    }
    return buildOcrFieldsPayload(fields, values);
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
    this.ocrText = '';
    this.localText = '';
    this.remoteText = '';
    this.localMsg = '';
    this.remoteMsg = '';
    this.idResults = [];
    this.plateResults = [];
    this.notice = '正在计算 SHA256 与读取尺寸…';
    try {
      this.sha = await captureService.sha256File(r.path);
    } catch (e) {
      this.sha = '';
    }
    const dims: number[] = await captureService.imageDimensions(r.path);
    this.imgW = dims[0];
    this.imgH = dims[1];
    if (this.title.trim().length === 0) {
      this.title = `${this.saveKind === 'vehicle' ? '车辆/车牌' : '文书'}识别 ${formatDateTime(Date.now())}`;
    }
    this.notice = `已导入 ${formatBytes(this.fileSize)}（${this.imgW}×${this.imgH}），可点“桌面视觉识别”或“端侧 OCR”`;
    const dcap: Record<string, Object> = {};
    dcap['bytes'] = this.fileSize;
    dcap['kind'] = this.saveKind;
    stepReporter.step('recognize', 'captured', this.caseId, this.caseLabel, 'ok', dcap,
      refs1('captureRef', captureService.fileNameOf(this.path)));
    void this.runLocalOcr();
  }

  private async takePhoto(): Promise<void> {
    if (!(await this.ensureReady())) {
      return;
    }
    const r: MediaPickResult = await captureService.capturePhotoByCamera();
    await this.afterPick(r);
  }

  private async pickPhoto(): Promise<void> {
    if (!(await this.ensureReady())) {
      return;
    }
    const r: MediaPickResult = await captureService.pickImageFromGallery();
    await this.afterPick(r);
  }

  private async runLocalOcr(): Promise<void> {
    if (this.localBusy || this.path.length === 0) {
      return;
    }
    const pickedPath: string = this.path;
    this.localBusy = true;
    this.localMsg = '端侧 OCR 识别中…';
    let src: image.ImageSource | null = null;
    let pm: image.PixelMap | null = null;
    let ocrInited: boolean = false;
    try {
      src = image.createImageSource(pickedPath);
      const info: image.ImageInfo = await src.getImageInfo();
      const maxSide: number = 1600;
      const scale: number = Math.min(1, maxSide / Math.max(1, Math.max(info.size.width, info.size.height)));
      pm = await src.createPixelMap({
        desiredSize: {
          width: Math.max(1, Math.round(info.size.width * scale)),
          height: Math.max(1, Math.round(info.size.height * scale))
        }
      });
      await textRecognition.init();
      ocrInited = true;
      const res: textRecognition.TextRecognitionResult = await textRecognition.recognizeText({ pixelMap: pm });
      const txt: string = (res.value ?? '').trim();
      // 识别期间用户可能已切换图片：丢弃过期结果
      if (pickedPath !== this.path) {
        return;
      }
      this.localText = txt;
      if (txt.length > 0) {
        this.localMsg = '端侧 OCR 完成';
        if (this.ocrText.trim().length === 0) {
          this.ocrText = txt;
          this.revalidate(txt);
        }
      } else {
        this.localMsg = '端侧 OCR 未识别到文字';
      }
    } catch (e) {
      const msg: string = e instanceof Error ? (e as Error).message : JSON.stringify(e);
      if (pickedPath === this.path) {
        this.localMsg = `端侧 OCR 不可用/失败：${msg.length > 0 ? msg : '未知错误'}`;
      }
    } finally {
      if (ocrInited) {
        try {
          await textRecognition.release();
        } catch (e4) { /* ignore */ }
      }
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
      this.localBusy = false;
    }
  }

  private async runRemoteVision(): Promise<void> {
    if (this.remoteBusy || this.path.length === 0) {
      return;
    }
    this.remoteBusy = true;
    this.remoteMsg = '正在调用桌面视觉服务（/vision/analyze）…';
    try {
      const txt: string = await agentClient.analyzeImage(agentRepo.getConfig(), this.path, this.caseId.trim());
      this.remoteText = txt;
      this.remoteMsg = '桌面视觉识别完成';
      this.ocrText = this.ocrText.trim().length > 0 ? `${this.ocrText.trim()}\n${txt}` : txt;
      this.revalidate(this.ocrText);
    } catch (e) {
      const msg: string = e instanceof Error ? (e as Error).message : JSON.stringify(e);
      const lower: string = msg.toLowerCase();
      const hint: string = (lower.indexOf('503') >= 0 || lower.indexOf('vision_unavailable') >= 0 || msg.indexOf('视觉') >= 0)
        ? '未配置视觉服务或服务不可用' : '视觉识别失败';
      this.remoteMsg = `${hint}：${msg.length > 0 ? msg : '未知错误'}`;
    } finally {
      this.remoteBusy = false;
    }
  }

  private validationSummary(): string {
    const parts: string[] = [];
    for (const id of this.idResults) {
      parts.push(id.valid ? `身份证 ${id.normalized} 校验通过（出生 ${id.birth} · ${id.gender}）`
        : `身份证 ${id.normalized} 校验失败：${id.reason}`);
    }
    for (const p of this.plateResults) {
      parts.push(p.valid ? `${p.kind} ${p.normalized} 格式通过`
        : `车牌 ${p.normalized} 校验失败：${p.reason}`);
    }
    return parts.join('；');
  }

  /**
   * confirmMode=true：「确认后上传」要求全部候选字段已勾选“已核对”，meta.fields_confirmed=true；
   * confirmMode=false：「直接上传待桌面复核」，meta.fields_confirmed=false 进入桌面复核队列。
   */
  private async upload(confirmMode: boolean): Promise<void> {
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
      this.error = '请先拍照或选择图片';
      return;
    }
    if (this.ocrText.trim().length === 0) {
      this.error = '识别文本为空：可先识别或手动输入/校正文本后再保存';
      return;
    }
    if (confirmMode && !this.allFieldsConfirmed()) {
      this.error = `还有 ${this.unconfirmedCount()} 个候选字段未勾选“已核对”：请逐项核对勾选后再确认上传，或使用“直接上传待桌面复核”`;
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
    const text: string = this.ocrText.trim();
    const title: string = this.title.trim().length > 0 ? this.title.trim() : `识别 ${formatDateTime(now)}`;
    const device: string = this.deviceName.length > 0 ? this.deviceName : captureService.getDeviceModel();
    const idList: string[] = [];
    for (const id of this.idResults) {
      idList.push(id.normalized);
    }
    const plateList: string[] = [];
    for (const p of this.plateResults) {
      plateList.push(p.normalized);
    }
    const meta: Record<string, Object> = {
      'capture_type': this.saveKind === 'vehicle' ? '车辆' : '文书',
      'ocr_text': text,
      'ocr_local': this.localText,
      'ocr_remote': this.remoteText,
      'id_numbers': idList,
      'plates': plateList,
      'validation': this.validationSummary(),
      'ocr_fields': this.currentOcrPayload(),
      'fields_confirmed': confirmMode,
      'ocr_review_mode': confirmMode ? 'confirmed_on_device' : 'pending_desktop_review',
      'device': device,
      'watermark_text': buildWatermarkText(this.caseLabel.length > 0 ? this.caseLabel : this.caseId, title, formatDateTime(now), device),
      'source': 'harmony',
      'width': this.imgW,
      'height': this.imgH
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
      kind: this.saveKind,
      title: title,
      localPath: this.path,
      mime: this.mime.length > 0 ? this.mime : captureService.mimeOfFile(this.path),
      fileName: captureService.fileNameOf(this.path),
      meta: meta,
      sha256: this.sha,
      clientId: `cap_${now}_${Math.floor(Math.random() * 1000000)}`
    };
    this.notice = confirmMode ? '正在上传已人工核对的识别结果…' : '正在上传识别结果（待桌面复核）…';
    const rcap: Record<string, string> = {};
    rcap['taskId'] = req.clientId;
    const dstart: Record<string, Object> = {};
    dstart['confirmMode'] = confirmMode;
    dstart['kind'] = this.saveKind;
    stepReporter.step('recognize', 'upload_started', this.caseId, this.caseLabel, 'started', dstart, rcap);
    try {
      const r: CaptureUploadResult = await captureService.uploadCapture(req);
      this.resultOk = r.ok;
      this.resultWarn = !r.ok && r.queued;
      const rref: Record<string, string> = {};
      if (r.captureId.length > 0) { rref['captureId'] = r.captureId; } else { rref['taskId'] = req.clientId; }
      if (r.evidenceId.length > 0) { rref['evidenceRef'] = r.evidenceId; }
      const dr: Record<string, Object> = {};
      dr['confirmMode'] = confirmMode;
      dr['kind'] = this.saveKind;
      dr['status'] = r.status;
      stepReporter.step('recognize', 'uploaded', this.caseId, this.caseLabel,
        r.ok ? 'ok' : (r.queued ? 'queued' : 'failed'), dr, rref);
      if (r.ok) {
        this.resultText = `上传成功${r.code.length > 0 ? '：编号 ' + r.code : ''}${r.evidenceId.length > 0 ? ' · 证物 ' + r.evidenceId : ''}` +
          `（${confirmMode ? '字段已人工核对' : '待桌面复核'}）`;
        this.notice = confirmMode ? '已核对识别结果已上传到犀照' : '识别结果已上传（fields_confirmed=false，待桌面复核）';
        promptAction.showToast({ message: confirmMode ? '已核对识别结果已上传' : '识别结果已上传（待桌面复核）' });
      } else if (r.queued) {
        this.resultText = r.status === 'failed_manual' ? `需人工处理：${r.message}` : `待同步：${r.message}`;
        this.notice = r.status === 'failed_manual' ? '服务端拒绝，已存为需人工处理' : '已加入待同步队列';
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
      stepReporter.step('recognize', 'uploaded', this.caseId, this.caseLabel, 'failed', undefined, rcap);
    } finally {
      this.uploading = false;
    }
  }

  build() {
    Column({ space: 10 }) {
      Row({ space: 8 }) {
        Text('证件/车牌/文书识别').fontSize(18).fontWeight(FontWeight.Bold).fontColor(Theme.TEXT_PRIMARY).layoutWeight(1)
        Text('返回采集中心').fontSize(11).fontColor(Theme.QUANTUM_BLUE).onClick((): void => { this.onDone(); })
      }.width('100%')
      Text(this.caseId.length > 0 ? `关联案件：${this.caseLabel.length > 0 ? this.caseLabel : this.caseId}` : '未选择案件：请返回采集中心顶部选择案件')
        .fontSize(11).fontColor(this.caseId.length > 0 ? Theme.TEXT_SECONDARY : Theme.WARNING).width('100%')

      Row({ space: 8 }) {
        Button('系统相机拍照').layoutWeight(1).height(40).type(ButtonType.Capsule)
          .backgroundColor(Theme.QUANTUM_BLUE).fontColor('#FFFFFF').fontSize(12)
          .onClick((): void => { void this.takePhoto(); })
        Button('相册选择图片').layoutWeight(1).height(40).type(ButtonType.Capsule)
          .backgroundColor(Theme.GLASS_STRONG).fontColor(Theme.TEXT_PRIMARY).fontSize(12)
          .onClick((): void => { void this.pickPhoto(); })
      }.width('100%')

      if (this.path.length > 0) {
        Image(this.previewUri())
          .width('100%').height(220).objectFit(ImageFit.Contain)
          .backgroundColor('#0B1220').borderRadius(12)
        Text(`${this.mime} · ${formatBytes(this.fileSize)} · ${this.imgW}×${this.imgH}`)
          .fontSize(10).fontColor(Theme.TEXT_TERTIARY).width('100%')

        Row({ space: 8 }) {
          Button(this.remoteBusy ? '桌面视觉识别中…' : '桌面视觉识别').layoutWeight(1).height(38).type(ButtonType.Capsule)
            .backgroundColor(Theme.ACCENT_PURPLE).fontColor('#FFFFFF').fontSize(12)
            .enabled(!this.remoteBusy)
            .onClick((): void => { void this.runRemoteVision(); })
          Button(this.localBusy ? '端侧 OCR 中…' : '端侧 OCR').layoutWeight(1).height(38).type(ButtonType.Capsule)
            .backgroundColor(Theme.QUANTUM_BLUE).fontColor('#FFFFFF').fontSize(12)
            .enabled(!this.localBusy)
            .onClick((): void => { void this.runLocalOcr(); })
        }.width('100%')
        if (this.remoteMsg.length > 0) {
          Text(this.remoteMsg).fontSize(10)
            .fontColor(this.remoteText.length > 0 ? Theme.SUCCESS : Theme.WARNING).width('100%')
        }
        if (this.localMsg.length > 0) {
          Text(this.localMsg).fontSize(10)
            .fontColor(this.localText.length > 0 ? Theme.SUCCESS : Theme.TEXT_TERTIARY).width('100%')
        }

        Text('识别文本（可手动校正，保存时写入 meta.ocr_text）').fontSize(11).fontColor(Theme.TEXT_SECONDARY).width('100%')
        TextArea({ placeholder: '识别结果或手动输入，例如：姓名 张三 身份证 11010519491231002X 车牌 京A12345', text: this.ocrText })
          .height(110).width('100%')
          .onChange((v: string): void => {
            this.ocrText = v;
            this.revalidate(v);
          })

        Column({ space: 4 }) {
          Text('本地确定性校验').fontSize(11).fontWeight(FontWeight.Medium).fontColor(Theme.TEXT_PRIMARY).width('100%')
          if (this.idResults.length === 0 && this.plateResults.length === 0) {
            Text('未在文本中提取到身份证号或车牌号').fontSize(10).fontColor(Theme.TEXT_TERTIARY).width('100%')
          }
          ForEach(this.idResults, (id: IdCardResult, idx: number) => {
            Text(`${id.valid ? '✓' : '✗'} 身份证 ${id.normalized}：${id.reason}${id.birth.length > 0 ? `（${id.birth} ${id.gender}）` : ''}`)
              .fontSize(11).fontColor(id.valid ? Theme.SUCCESS : Theme.ERROR).width('100%')
              .maxLines(1).textOverflow({ overflow: TextOverflow.Ellipsis })
          }, (id: IdCardResult, idx: number): string => `id_${idx}_${id.normalized}_${id.valid}`)
          ForEach(this.plateResults, (p: PlateResult, idx: number) => {
            Text(`${p.valid ? '✓' : '✗'} 车牌 ${p.normalized}：${p.valid ? p.kind + ' ' + p.reason : p.reason}`)
              .fontSize(11).fontColor(p.valid ? Theme.SUCCESS : Theme.ERROR).width('100%')
              .maxLines(1).textOverflow({ overflow: TextOverflow.Ellipsis })
          }, (p: PlateResult, idx: number): string => `pl_${idx}_${p.normalized}_${p.valid}`)
        }
        .width('100%').padding(10).backgroundColor(Theme.GLASS_CARD).borderRadius(12)

        Column({ space: 6 }) {
          Row({ space: 6 }) {
            Text('OCR 候选字段复核').fontSize(11).fontWeight(FontWeight.Medium).fontColor(Theme.TEXT_PRIMARY).layoutWeight(1)
            Text(`已核对 ${this.ocrFields.length - this.unconfirmedCount()}/${this.ocrFields.length}`)
              .fontSize(10).fontColor(this.allFieldsConfirmed() ? Theme.SUCCESS : Theme.WARNING)
          }.width('100%')
          if (this.ocrFields.length === 0) {
            Text('未从识别文本中抽取到候选字段（身份证号/姓名/住址/车牌/VIN/有效期）；可直接上传或补录文本').fontSize(10).fontColor(Theme.TEXT_TERTIARY).width('100%')
          }
          ForEach(this.ocrFields, (f: OcrFieldEdit, idx: number) => {
            Column({ space: 3 }) {
              Row({ space: 6 }) {
                Text(f.label).fontSize(11).fontWeight(FontWeight.Medium).fontColor(Theme.TEXT_PRIMARY)
                Text('自动识别-需人工核对').fontSize(9).fontColor(Theme.WARNING)
                  .backgroundColor('rgba(245,158,11,0.14)').padding({ left: 5, right: 5, top: 1, bottom: 1 }).borderRadius(5)
                Blank()
                Text(f.confirmed ? '☑ 已核对' : '☐ 已核对').fontSize(11)
                  .fontColor(f.confirmed ? Theme.SUCCESS : Theme.TEXT_SECONDARY)
                  .onClick((): void => { this.toggleOcrField(idx); })
              }.width('100%')
              TextInput({ placeholder: `请核对${f.label}`, text: f.value })
                .height(38).width('100%')
                .onChange((v: string): void => { this.onOcrFieldChange(idx, v); })
              Text(`${f.valid ? '✓ ' : '✗ '}${f.reason}`).fontSize(10)
                .fontColor(f.valid ? Theme.SUCCESS : Theme.ERROR).width('100%')
            }
            .width('100%').padding(8).backgroundColor(Theme.GLASS_STRONG).borderRadius(10)
          }, (f: OcrFieldEdit, idx: number): string => `${f.key}_${idx}_${f.confirmed}_${f.valid}`)
        }
        .width('100%').padding(10).backgroundColor(Theme.GLASS_CARD).borderRadius(12)
        .border({ width: 1, color: Theme.GLASS_BORDER })

        Flex({ wrap: FlexWrap.Wrap, alignItems: ItemAlign.Center }) {
          Text('保存类型').fontSize(11).fontColor(Theme.TEXT_SECONDARY).margin({ right: 8, bottom: 4 })
          ForEach(['document', 'vehicle'], (k: string) => {
            Text(k === 'document' ? '文书(document)' : '车辆/车牌(vehicle)')
              .fontSize(11)
              .fontColor(this.saveKind === k ? '#FFFFFF' : Theme.TEXT_PRIMARY)
              .backgroundColor(this.saveKind === k ? Theme.QUANTUM_BLUE : Theme.GLASS_STRONG)
              .padding({ left: 10, right: 10, top: 5, bottom: 5 }).borderRadius(9)
              .margin({ right: 6, bottom: 4 })
              .onClick((): void => { this.saveKind = k; })
          }, (k: string) => k)
        }.width('100%')

        TextInput({ placeholder: '标题，例如 嫌疑人身份证识别', text: this.title })
          .onChange((v: string): void => { this.title = v; })
        Button(this.uploading ? '上传中…' : '确认后上传（字段全部已核对）')
          .width('100%').height(44).type(ButtonType.Capsule)
          .backgroundColor(Theme.ACCENT_PURPLE).fontColor('#FFFFFF')
          .enabled(!this.uploading)
          .onClick((): void => { void this.upload(true); })
        Button(this.uploading ? '上传中…' : '直接上传待桌面复核（fields_confirmed=false）')
          .width('100%').height(42).type(ButtonType.Capsule)
          .backgroundColor(Theme.GLASS_STRONG).fontColor(Theme.TEXT_PRIMARY).fontSize(12)
          .enabled(!this.uploading)
          .onClick((): void => { void this.upload(false); })
        Text('“确认后上传”要求所有候选字段勾选“已核对”；“直接上传”写入 meta.fields_confirmed=false，进入桌面复核队列（仍上传 meta.ocr_fields）。')
          .fontSize(10).fontColor(Theme.TEXT_TERTIARY).width('100%')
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
