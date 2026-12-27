// 条形码/证物标签：优先 ScanKit 真实扫码（startScanForResult）与图片识别（detectBarcode.decode），
// 不可用时允许手动输入；本地确定性校验 EAN-13/EAN-8 校验位与 Code128 可编码性/模103校验值；
// 保存为 kind=barcode（有图片则上传图片，否则生成真实 UTF-8 文本记录上传）。
import { common } from '@kit.AbilityKit';
import { promptAction } from '@kit.ArkUI';
import { util } from '@kit.ArkTS';
import { scanBarcode, detectBarcode, scanCore } from '@kit.ScanKit';
import { Theme } from '../theme/Theme';
import { stepReporter, refs2 } from '../common/StepReporter';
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
  BarcodeCheck,
  SealCheckRecord,
  SealVerifyResult,
  addCodesFromInput,
  formatBytes,
  formatDateTime,
  removeSealCode,
  sealConclusionLabel,
  validateBarcode
} from './CapturePure';

function scanTypeName(t: scanCore.ScanType): string {
  if (t === scanCore.ScanType.QR_CODE) {
    return 'QR_CODE';
  }
  if (t === scanCore.ScanType.EAN13_CODE) {
    return 'EAN13';
  }
  if (t === scanCore.ScanType.EAN8_CODE) {
    return 'EAN8';
  }
  if (t === scanCore.ScanType.CODE128_CODE) {
    return 'CODE128';
  }
  if (t === scanCore.ScanType.CODE39_CODE) {
    return 'CODE39';
  }
  if (t === scanCore.ScanType.CODE93_CODE) {
    return 'CODE93';
  }
  if (t === scanCore.ScanType.CODABAR_CODE) {
    return 'CODABAR';
  }
  if (t === scanCore.ScanType.DATAMATRIX_CODE) {
    return 'DATAMATRIX';
  }
  if (t === scanCore.ScanType.PDF417_CODE) {
    return 'PDF417';
  }
  if (t === scanCore.ScanType.AZTEC_CODE) {
    return 'AZTEC';
  }
  if (t === scanCore.ScanType.UPC_A_CODE) {
    return 'UPC_A';
  }
  if (t === scanCore.ScanType.UPC_E_CODE) {
    return 'UPC_E';
  }
  if (t === scanCore.ScanType.ITF14_CODE) {
    return 'ITF14';
  }
  return 'UNKNOWN';
}

@Component
export struct BarcodeTool {
  @Prop caseId: string = '';
  @Prop caseLabel: string = '';
  @Prop deviceName: string = '';
  onDone: () => void = (): void => {};
  @State private barcodeText: string = '';
  @State private checkFormat: string = '';
  @State private checkValid: boolean = false;
  @State private checkDetail: string = '';
  @State private checkValue: string = '';
  @State private imagePath: string = '';
  @State private imageMime: string = '';
  @State private imageSize: number = 0;
  @State private imageSha: string = '';
  @State private scanTypeText: string = '';
  @State private title: string = '';
  @State private busy: boolean = false;
  @State private notice: string = '';
  @State private error: string = '';
  @State private uploading: boolean = false;
  @State private resultText: string = '';
  @State private resultOk: boolean = false;
  @State private resultWarn: boolean = false;
  // ===== 封签核对模式 =====
  @State private sealMode: boolean = false;
  @State private sealCodes: string[] = [];
  @State private sealInput: string = '';
  @State private sealNote: string = '';
  @State private sealBusy: boolean = false;
  @State private sealScanning: boolean = false;
  @State private sealResult: SealVerifyResult | null = null;
  @State private sealError: string = '';
  @State private sealNotice: string = '';
  @State private sealHistory: SealCheckRecord[] = [];
  @State private sealHistoryBusy: boolean = false;
  @State private sealHistoryError: string = '';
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
    if (this.imagePath.length === 0) {
      return '';
    }
    return this.imagePath.startsWith('file://') ? this.imagePath : `file://${this.imagePath}`;
  }

  private applyText(text: string): void {
    this.barcodeText = text;
    if (text.trim().length === 0) {
      this.checkFormat = '';
      this.checkValid = false;
      this.checkDetail = '';
      this.checkValue = '';
      return;
    }
    const r: BarcodeCheck = validateBarcode(text);
    this.checkFormat = r.format;
    this.checkValid = r.valid;
    this.checkDetail = r.detail;
    this.checkValue = r.checkValue;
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

  private async scanByCamera(): Promise<void> {
    if (this.busy) {
      return;
    }
    if (!(await this.ensureReady())) {
      return;
    }
    this.busy = true;
    this.error = '';
    this.notice = '正在打开系统扫码…';
    try {
      const supported: boolean = scanCore.isDefaultScanSupported();
      if (!supported) {
        this.error = '当前设备不支持系统默认扫码（ScanKit），请改用“图片识别”或手动输入';
        this.notice = '';
        return;
      }
      const res: scanBarcode.ScanResult = await scanBarcode.startScanForResult(
        getContext(this) as common.UIAbilityContext,
        { scanTypes: [scanCore.ScanType.ALL], enableMultiMode: false, enableAlbum: true }
      );
      const val: string = (res.originalValue ?? '').trim();
      if (val.length === 0) {
        this.error = '扫码未返回内容';
        return;
      }
      this.imagePath = '';
      this.imageMime = '';
      this.imageSize = 0;
      this.imageSha = '';
      this.scanTypeText = `系统扫码（${scanTypeName(res.scanType)}）`;
      this.applyText(val);
      this.notice = `扫码成功：${val}`;
    } catch (e) {
      const msg: string = this.errText(e as Object);
      const cancel: boolean = msg.indexOf('cancel') >= 0 || msg.indexOf('1000500002') >= 0;
      this.error = cancel ? '已取消扫码' : `系统扫码失败：${msg}（可改用图片识别或手动输入）`;
      this.notice = '';
    } finally {
      this.busy = false;
    }
  }

  private async decodeFromImage(): Promise<void> {
    if (this.busy) {
      return;
    }
    if (!(await this.ensureReady())) {
      return;
    }
    this.busy = true;
    this.error = '';
    this.notice = '请选择包含条形码的图片…';
    try {
      const r: MediaPickResult = await captureService.pickImageFromGallery();
      if (r.cancelled) {
        if (r.message.length > 0) {
          this.error = r.message;
        }
        this.notice = '';
        return;
      }
      this.imagePath = r.path;
      this.imageMime = r.mime;
      this.imageSize = r.size;
      this.imageSha = '';
      try {
        this.imageSha = await captureService.sha256File(r.path);
      } catch (e) {
        this.imageSha = '';
      }
      this.notice = '正在用 ScanKit 识别图片中的条形码…';
      let results: scanBarcode.ScanResult[] = [];
      try {
        results = await detectBarcode.decode({
          uri: `file://${r.path}`
        }, { scanTypes: [scanCore.ScanType.ALL] });
      } catch (e1) {
        try {
          results = await detectBarcode.decode({ uri: r.path }, { scanTypes: [scanCore.ScanType.ALL] });
        } catch (e2) {
          this.error = `图片条码识别失败：${this.errText(e2 as Object)}`;
          this.notice = '已保留图片；可手动输入条码内容后保存';
          return;
        }
      }
      if (results === undefined || results.length === 0) {
        this.error = '图片中未识别到条形码';
        this.notice = '已保留图片；可手动输入条码内容后保存';
        return;
      }
      let first: string = '';
      let firstType: string = 'UNKNOWN';
      for (const it of results) {
        const v: string = (it.originalValue ?? '').trim();
        if (v.length > 0) {
          first = v;
          firstType = scanTypeName(it.scanType);
          break;
        }
      }
      if (first.length === 0) {
        this.error = '识别结果为空';
        return;
      }
      this.scanTypeText = `图片识别（${firstType}，共 ${results.length} 个结果）`;
      this.applyText(first);
      this.notice = `识别成功：${first}`;
    } catch (e) {
      this.error = `图片识别失败：${this.errText(e as Object)}`;
      this.notice = '';
    } finally {
      this.busy = false;
    }
  }

  // ===== 封签核对模式方法 =====

  private addSealInput(): void {
    const before: number = this.sealCodes.length;
    const next: string[] = addCodesFromInput(this.sealCodes, this.sealInput);
    this.sealCodes = next;
    this.sealInput = '';
    this.sealNotice = next.length > before ? `已添加，共 ${next.length} 个封签编号` : '未新增（内容为空或重复）';
  }

  private async scanSealAdd(): Promise<void> {
    if (this.sealScanning) {
      return;
    }
    if (!(await this.ensureReady())) {
      return;
    }
    this.sealScanning = true;
    this.sealError = '';
    this.sealNotice = '正在打开系统扫码…';
    try {
      const supported: boolean = scanCore.isDefaultScanSupported();
      if (!supported) {
        this.sealError = '当前设备不支持系统默认扫码（ScanKit），请手动输入封签编号';
        this.sealNotice = '';
        return;
      }
      const res: scanBarcode.ScanResult = await scanBarcode.startScanForResult(
        getContext(this) as common.UIAbilityContext,
        { scanTypes: [scanCore.ScanType.ALL], enableMultiMode: false, enableAlbum: true }
      );
      const val: string = (res.originalValue ?? '').trim();
      if (val.length === 0) {
        this.sealError = '扫码未返回内容';
        this.sealNotice = '';
        return;
      }
      const before: number = this.sealCodes.length;
      const next: string[] = addCodesFromInput(this.sealCodes, val);
      this.sealCodes = next;
      if (next.length > before) {
        this.sealNotice = `已添加：${val}（共 ${next.length} 个）`;
      } else {
        this.sealNotice = `条码已存在（自动去重）：${val}`;
      }
    } catch (e) {
      const msg: string = this.errText(e as Object);
      const cancel: boolean = msg.indexOf('cancel') >= 0 || msg.indexOf('1000500002') >= 0;
      this.sealError = cancel ? '已取消扫码' : `系统扫码失败：${msg}（可手动输入封签编号）`;
      this.sealNotice = '';
    } finally {
      this.sealScanning = false;
    }
  }

  private removeSealCodeAt(code: string): void {
    this.sealCodes = removeSealCode(this.sealCodes, code);
    this.sealNotice = `已删除，剩余 ${this.sealCodes.length} 个`;
  }

  private async verifySeal(): Promise<void> {
    if (this.sealBusy) {
      return;
    }
    if (!(await this.ensureReady())) {
      return;
    }
    this.sealError = '';
    this.sealNotice = '';
    if (this.caseId.trim().length === 0) {
      this.sealError = '请先在采集中心顶部选择关联案件';
      return;
    }
    if (this.sealCodes.length === 0) {
      this.sealError = '请先扫码或手动输入至少一个封签编号';
      return;
    }
    this.sealBusy = true;
    this.sealNotice = `正在向桌面核对 ${this.sealCodes.length} 个封签编号…`;
    try {
      const r: SealVerifyResult = await captureService.sealVerify(this.caseId.trim(), this.sealCodes, this.sealNote);
      if (r.ok) {
        this.sealResult = r;
        this.sealNotice = `核对完成：${sealConclusionLabel(r.conclusion)}（期望 ${r.expectedCount} / 实扫 ${r.scannedCount}）`;
        promptAction.showToast({ message: `封签核对：${sealConclusionLabel(r.conclusion)}` });
        void this.loadSealHistory(true);
      } else {
        this.sealResult = null;
        this.sealError = r.error;
        this.sealNotice = '';
      }
    } catch (e) {
      this.sealResult = null;
      this.sealError = `封签核对异常：${this.errText(e as Object)}`;
      this.sealNotice = '';
    } finally {
      this.sealBusy = false;
    }
  }

  private async loadSealHistory(silent: boolean): Promise<void> {
    if (this.sealHistoryBusy) {
      return;
    }
    if (!(await this.ensureReady())) {
      return;
    }
    if (this.caseId.trim().length === 0) {
      this.sealHistoryError = '请先选择关联案件';
      return;
    }
    this.sealHistoryBusy = true;
    this.sealHistoryError = '';
    if (!silent) {
      this.sealNotice = '正在查询核对历史…';
    }
    try {
      const r = await captureService.sealChecks(this.caseId.trim());
      if (r.ok) {
        this.sealHistory = r.checks;
        if (!silent) {
          this.sealNotice = r.checks.length > 0 ? `历史核对记录 ${r.checks.length} 条` : '暂无历史核对记录';
        }
      } else {
        this.sealHistoryError = r.error;
        if (!silent) {
          this.sealNotice = '';
        }
      }
    } catch (e) {
      this.sealHistoryError = `查询核对历史异常：${this.errText(e as Object)}`;
    } finally {
      this.sealHistoryBusy = false;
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
    const codeText: string = this.barcodeText.trim();
    if (codeText.length === 0) {
      this.error = '请先扫码、图片识别或手动输入条码内容';
      return;
    }
    this.uploading = true;
    this.error = '';
    this.resultText = '';
    const now: number = Date.now();
    const title: string = this.title.trim().length > 0 ? this.title.trim() : `条码/证物标签 ${formatDateTime(now)}`;
    const device: string = this.deviceName.length > 0 ? this.deviceName : captureService.getDeviceModel();
    const extra: Record<string, Object> = {
      'barcode_text': codeText,
      'barcode_format': this.checkFormat,
      'barcode_valid': this.checkValid,
      'barcode_check_value': this.checkValue,
      'barcode_detail': this.checkDetail,
      'barcode_source': this.scanTypeText.length > 0 ? this.scanTypeText : '手动输入'
    };
    const meta: Record<string, Object> = buildCaptureMeta(
      this.caseId, this.caseLabel, this.deviceName, title, '证物标签', now, extra);
    let localPath: string = this.imagePath;
    let mime: string = this.imageMime;
    let fileName: string = '';
    let sha: string = this.imageSha;
    try {
      if (localPath.length > 0) {
        fileName = captureService.fileNameOf(localPath);
        if (mime.length === 0) {
          mime = captureService.mimeOfFile(localPath);
        }
        if (sha.length !== 64) {
          sha = await captureService.sha256File(localPath);
        }
      } else {
        // 扫码/手动输入无图片：生成真实 UTF-8 文本记录文件作为上传载体
        const lines: string[] = [
          '闻简 · 条码/证物标签采集记录',
          `案件: ${this.caseLabel.length > 0 ? this.caseLabel : this.caseId}`,
          `标题: ${title}`,
          `时间: ${formatDateTime(now)}`,
          `设备: ${device}`,
          `条码内容: ${codeText}`,
          `格式校验: ${this.checkFormat} · ${this.checkDetail}`,
          `来源: ${this.scanTypeText.length > 0 ? this.scanTypeText : '手动输入'}`
        ];
        const content: string = lines.join('\n') + '\n';
        const enc: util.TextEncoder = new util.TextEncoder();
        const bytes: Uint8Array = enc.encodeInto(content);
        fileName = `barcode_${now}.txt`;
        localPath = `${captureService.mediaDir()}/${fileName}`;
        captureService.writeBytesFile(localPath, bytes);
        mime = 'text/plain';
        sha = await captureService.sha256File(localPath);
        meta['record_file'] = fileName;
      }
      this.notice = '正在上传…';
      const req: CaptureUploadReq = {
        caseId: this.caseId.trim(),
        kind: 'barcode',
        title: title,
        localPath: localPath,
        mime: mime,
        fileName: fileName,
        meta: meta,
        sha256: sha,
        clientId: genClientId()
      };
      const dstart: Record<string, Object> = {};
      dstart['format'] = this.checkFormat;
      dstart['valid'] = this.checkValid;
      stepReporter.step('barcode', 'upload_started', this.caseId, this.caseLabel, 'started', dstart,
        refs2('taskId', req.clientId, 'captureRef', fileName));
      const r: CaptureUploadResult = await captureService.uploadCapture(req);
      const okText: string = `上传成功：${this.checkValid ? '校验通过' : '校验未通过（已记录）'}${r.code.length > 0 ? ' · 编号 ' + r.code : ''}`;
      const view: UploadResultView = describeUploadResult(r, okText);
      this.resultOk = view.ok;
      this.resultWarn = view.warn;
      this.resultText = view.text;
      const rref: Record<string, string> = {};
      if (r.captureId.length > 0) { rref['captureId'] = r.captureId; } else { rref['taskId'] = req.clientId; }
      if (r.evidenceId.length > 0) { rref['evidenceRef'] = r.evidenceId; }
      const dres: Record<string, Object> = {};
      dres['format'] = this.checkFormat;
      dres['valid'] = this.checkValid;
      dres['status'] = r.status;
      stepReporter.step('barcode', 'uploaded', this.caseId, this.caseLabel,
        r.ok ? 'ok' : (r.queued ? 'queued' : 'failed'), dres, rref);
      if (r.ok) {
        this.notice = '条码已上传到犀照';
        promptAction.showToast({ message: '条码已上传' });
      } else {
        this.notice = view.notice;
        promptAction.showToast({ message: view.toast });
      }
    } catch (e) {
      this.resultOk = false;
      this.resultWarn = false;
      this.resultText = `上传异常：${this.errText(e as Object)}`;
      this.error = this.resultText;
      stepReporter.step('barcode', 'uploaded', this.caseId, this.caseLabel, 'failed');
    } finally {
      this.uploading = false;
    }
  }

  @Builder
  SealPanel() {
    Column({ space: 10 }) {
      Row({ space: 8 }) {
        Button(this.sealScanning ? '扫码中…' : '连续扫码添加').layoutWeight(1).height(40).type(ButtonType.Capsule)
          .backgroundColor(Theme.QUANTUM_BLUE).fontColor('#FFFFFF').fontSize(12)
          .enabled(!this.sealScanning)
          .onClick((): void => { void this.scanSealAdd(); })
        Button(this.sealHistoryBusy ? '查询中…' : '查看核对历史').layoutWeight(1).height(40).type(ButtonType.Capsule)
          .backgroundColor(Theme.GLASS_STRONG).fontColor(Theme.TEXT_PRIMARY).fontSize(12)
          .enabled(!this.sealHistoryBusy)
          .onClick((): void => { void this.loadSealHistory(false); })
      }.width('100%')

      Row({ space: 6 }) {
        TextInput({ placeholder: '手动输入封签编号（可逗号/空格分隔多个）', text: this.sealInput })
          .layoutWeight(1)
          .onChange((v: string): void => { this.sealInput = v; })
        Button('添加').height(38).type(ButtonType.Capsule)
          .backgroundColor(Theme.GLASS_STRONG).fontColor(Theme.TEXT_PRIMARY).fontSize(12)
          .onClick((): void => { this.addSealInput(); })
      }.width('100%')

      Column({ space: 6 }) {
        Row({ space: 8 }) {
          Text(`已扫封签编号（${this.sealCodes.length}）`).fontSize(12).fontWeight(FontWeight.Medium)
            .fontColor(Theme.TEXT_PRIMARY).layoutWeight(1)
          if (this.sealCodes.length > 0) {
            Text('清空').fontSize(11).fontColor(Theme.ERROR)
              .onClick((): void => {
                this.sealCodes = [];
                this.sealResult = null;
                this.sealNotice = '已清空封签编号';
              })
          }
        }.width('100%')
        if (this.sealCodes.length === 0) {
          Text('尚未添加封签编号：可连续扫码（自动去重）或手动输入').fontSize(10).fontColor(Theme.TEXT_TERTIARY).width('100%')
        } else {
          ForEach(this.sealCodes, (code: string, idx: number) => {
            Row({ space: 8 }) {
              Text(`${idx + 1}. ${code}`).fontSize(12).fontColor(Theme.TEXT_PRIMARY).layoutWeight(1)
                .maxLines(1).textOverflow({ overflow: TextOverflow.Ellipsis })
              Text('删除').fontSize(11).fontColor(Theme.ERROR)
                .padding({ left: 8, right: 8, top: 4, bottom: 4 })
                .backgroundColor('rgba(239,68,68,0.08)').borderRadius(8)
                .onClick((): void => { this.removeSealCodeAt(code); })
            }.width('100%').padding({ top: 3, bottom: 3 })
          }, (code: string, idx: number): string => `${code}_${idx}`)
        }
      }
      .width('100%').padding(10).backgroundColor(Theme.GLASS_CARD).borderRadius(12)
      .border({ width: 1, color: Theme.GLASS_BORDER })

      TextInput({ placeholder: '核对附注（可选；修改后可重新核对保存）', text: this.sealNote })
        .onChange((v: string): void => { this.sealNote = v; })

      Button(this.sealBusy ? '核对中…' : `发起封签核对（${this.sealCodes.length} 个）`)
        .width('100%').height(44).type(ButtonType.Capsule)
        .backgroundColor(Theme.ACCENT_PURPLE).fontColor('#FFFFFF')
        .enabled(!this.sealBusy)
        .onClick((): void => { void this.verifySeal(); })

      if (this.sealNotice.length > 0) {
        Text(this.sealNotice).fontSize(11).fontColor(Theme.TEXT_SECONDARY).width('100%')
      }
      if (this.sealError.length > 0) {
        Text(this.sealError).fontSize(11).fontColor(Theme.ERROR).width('100%')
      }

      if (this.sealResult !== null) {
        Column({ space: 6 }) {
          Row({ space: 8 }) {
            Text(sealConclusionLabel(this.sealResult.conclusion)).fontSize(13).fontWeight(FontWeight.Bold)
              .fontColor('#FFFFFF')
              .backgroundColor(this.sealResult.conclusion === 'match' ? Theme.SUCCESS : Theme.ERROR)
              .padding({ left: 12, right: 12, top: 4, bottom: 4 }).borderRadius(10)
            Text(`期望 ${this.sealResult.expectedCount} · 实扫 ${this.sealResult.scannedCount}`)
              .fontSize(11).fontColor(Theme.TEXT_SECONDARY).layoutWeight(1)
          }.width('100%')
          if (this.sealResult.checkId.length > 0) {
            Text(`核对编号：${this.sealResult.checkId}`).fontSize(10).fontColor(Theme.TEXT_TERTIARY).width('100%')
          }
          Text(`一致 matched（${this.sealResult.matched.length}）`).fontSize(11).fontColor(Theme.SUCCESS).width('100%')
          if (this.sealResult.matched.length === 0) {
            Text('  无').fontSize(11).fontColor(Theme.TEXT_TERTIARY).width('100%')
          }
          ForEach(this.sealResult.matched, (c: string, i: number) => {
            Text(`  ✓ ${c}`).fontSize(11).fontColor(Theme.SUCCESS).width('100%')
              .maxLines(1).textOverflow({ overflow: TextOverflow.Ellipsis })
          }, (c: string, i: number): string => `m_${i}_${c}`)
          Text(`缺失 missing（${this.sealResult.missing.length}）`).fontSize(11).fontColor(Theme.ERROR).width('100%')
          if (this.sealResult.missing.length === 0) {
            Text('  无').fontSize(11).fontColor(Theme.TEXT_TERTIARY).width('100%')
          }
          ForEach(this.sealResult.missing, (c: string, i: number) => {
            Text(`  ✗ ${c}`).fontSize(11).fontColor(Theme.ERROR).width('100%')
              .maxLines(1).textOverflow({ overflow: TextOverflow.Ellipsis })
          }, (c: string, i: number): string => `x_${i}_${c}`)
          Text(`非预期 unexpected（${this.sealResult.unexpected.length}）`).fontSize(11).fontColor(Theme.WARNING).width('100%')
          if (this.sealResult.unexpected.length === 0) {
            Text('  无').fontSize(11).fontColor(Theme.TEXT_TERTIARY).width('100%')
          }
          ForEach(this.sealResult.unexpected, (c: string, i: number) => {
            Text(`  ! ${c}`).fontSize(11).fontColor(Theme.WARNING).width('100%')
              .maxLines(1).textOverflow({ overflow: TextOverflow.Ellipsis })
          }, (c: string, i: number): string => `u_${i}_${c}`)
        }
        .width('100%').padding(10).backgroundColor(Theme.GLASS_CARD).borderRadius(12)
        .border({ width: 1, color: Theme.GLASS_BORDER })
      }

      Column({ space: 6 }) {
        Text('核对历史（GET /capture/seal/checks）').fontSize(12).fontWeight(FontWeight.Medium)
          .fontColor(Theme.TEXT_PRIMARY).width('100%')
        if (this.sealHistoryError.length > 0) {
          Text(this.sealHistoryError).fontSize(11).fontColor(Theme.ERROR).width('100%')
        }
        if (this.sealHistory.length === 0) {
          Text('暂无历史记录（点击“查看核对历史”查询当前案件）').fontSize(10).fontColor(Theme.TEXT_TERTIARY).width('100%')
        } else {
          ForEach(this.sealHistory, (h: SealCheckRecord, i: number) => {
            Column({ space: 2 }) {
              Row({ space: 6 }) {
                Text(sealConclusionLabel(h.conclusion)).fontSize(10).fontColor('#FFFFFF')
                  .backgroundColor(h.conclusion === 'match' ? Theme.SUCCESS : Theme.ERROR)
                  .padding({ left: 6, right: 6, top: 2, bottom: 2 }).borderRadius(6)
                Text(`${h.createdAt.length > 0 ? h.createdAt : '时间未知'} · 实扫 ${h.scannedCount}/期望 ${h.expectedCount}`)
                  .fontSize(10).fontColor(Theme.TEXT_SECONDARY).layoutWeight(1)
              }.width('100%')
              if (h.missing.length > 0 || h.unexpected.length > 0) {
                Text(`缺失 ${h.missing.length} · 非预期 ${h.unexpected.length}${h.note.length > 0 ? ' · 附注：' + h.note : ''}`)
                  .fontSize(10).fontColor(Theme.TEXT_TERTIARY).width('100%')
              } else if (h.note.length > 0) {
                Text(`附注：${h.note}`).fontSize(10).fontColor(Theme.TEXT_TERTIARY).width('100%')
              }
            }.width('100%').padding({ top: 4, bottom: 4 })
          }, (h: SealCheckRecord, i: number): string => `${h.checkId}_${i}`)
        }
      }
      .width('100%').padding(10).backgroundColor(Theme.GLASS_CARD).borderRadius(12)
      .border({ width: 1, color: Theme.GLASS_BORDER })

      Text('封签核对使用桌面 /capture/seal/verify（X-Sync-Token）；离线或失败显示真实错误，不伪造结果。')
        .fontSize(10).fontColor(Theme.TEXT_TERTIARY).width('100%')
    }
    .width('100%')
  }

  build() {
    Column({ space: 10 }) {
      Row({ space: 8 }) {
        Text('条形码 / 证物标签').fontSize(18).fontWeight(FontWeight.Bold).fontColor(Theme.TEXT_PRIMARY).layoutWeight(1)
        Text('返回采集中心').fontSize(11).fontColor(Theme.QUANTUM_BLUE).onClick((): void => { this.onDone(); })
      }.width('100%')
      Text(this.caseId.length > 0 ? `关联案件：${this.caseLabel.length > 0 ? this.caseLabel : this.caseId}` : '未选择案件：请返回采集中心顶部选择案件')
        .fontSize(11).fontColor(this.caseId.length > 0 ? Theme.TEXT_SECONDARY : Theme.WARNING).width('100%')

      Row({ space: 8 }) {
        Text('普通扫码')
          .fontSize(11)
          .fontColor(!this.sealMode ? '#FFFFFF' : Theme.TEXT_PRIMARY)
          .backgroundColor(!this.sealMode ? Theme.QUANTUM_BLUE : Theme.GLASS_STRONG)
          .padding({ left: 12, right: 12, top: 6, bottom: 6 }).borderRadius(10)
          .onClick((): void => { this.sealMode = false; })
        Text('封签核对模式')
          .fontSize(11)
          .fontColor(this.sealMode ? '#FFFFFF' : Theme.TEXT_PRIMARY)
          .backgroundColor(this.sealMode ? Theme.ACCENT_PURPLE : Theme.GLASS_STRONG)
          .padding({ left: 12, right: 12, top: 6, bottom: 6 }).borderRadius(10)
          .onClick((): void => { this.sealMode = true; })
      }.width('100%')

      if (this.sealMode) {
        this.SealPanel()
      } else {
      Row({ space: 8 }) {
        Button(this.busy ? '识别中…' : '系统扫码').layoutWeight(1).height(40).type(ButtonType.Capsule)
          .backgroundColor(Theme.QUANTUM_BLUE).fontColor('#FFFFFF').fontSize(12)
          .enabled(!this.busy)
          .onClick((): void => { void this.scanByCamera(); })
        Button(this.busy ? '识别中…' : '图片识别条码').layoutWeight(1).height(40).type(ButtonType.Capsule)
          .backgroundColor(Theme.GLASS_STRONG).fontColor(Theme.TEXT_PRIMARY).fontSize(12)
          .enabled(!this.busy)
          .onClick((): void => { void this.decodeFromImage(); })
      }.width('100%')

      if (this.imagePath.length > 0) {
        Image(this.previewUri())
          .width('100%').height(180).objectFit(ImageFit.Contain)
          .backgroundColor('#0B1220').borderRadius(12)
        Text(`图片：${formatBytes(this.imageSize)} · ${this.imageMime}`).fontSize(10).fontColor(Theme.TEXT_TERTIARY).width('100%')
      }

      Text('条码内容（可手动输入/校正）').fontSize(11).fontColor(Theme.TEXT_SECONDARY).width('100%')
      TextInput({ placeholder: '扫码结果或手动输入，例如 6901234567892', text: this.barcodeText })
        .onChange((v: string): void => { this.applyText(v); })
      if (this.checkFormat.length > 0) {
        Column({ space: 3 }) {
          Row({ space: 6 }) {
            Text(this.checkFormat).fontSize(11).fontColor('#FFFFFF')
              .backgroundColor(Theme.QUANTUM_BLUE).borderRadius(8).padding({ left: 8, right: 8, top: 3, bottom: 3 })
            Text(this.checkValid ? '校验通过' : '校验未通过').fontSize(11)
              .fontColor(this.checkValid ? Theme.SUCCESS : Theme.ERROR)
            if (this.checkValue.length > 0) {
              Text(`校验位/值 ${this.checkValue}`).fontSize(10).fontColor(Theme.TEXT_TERTIARY)
            }
          }.width('100%')
          Text(this.checkDetail).fontSize(11).fontColor(Theme.TEXT_SECONDARY).width('100%')
        }
        .width('100%').padding(10).backgroundColor(Theme.GLASS_CARD).borderRadius(12)
      }
      if (this.scanTypeText.length > 0) {
        Text(`识别来源：${this.scanTypeText}`).fontSize(10).fontColor(Theme.TEXT_TERTIARY).width('100%')
      }
      Text(this.imagePath.length > 0 ? '保存载体：识别图片（meta.barcode_text）' : '保存载体：扫码/手动输入将生成真实 UTF-8 文本记录文件上传')
        .fontSize(10).fontColor(Theme.TEXT_TERTIARY).width('100%')

      TextInput({ placeholder: '标题，例如 物证袋条码', text: this.title })
        .onChange((v: string): void => { this.title = v; })
      Button(this.uploading ? '上传中…' : '保存为条码/证物标签')
        .width('100%').height(44).type(ButtonType.Capsule)
        .backgroundColor(Theme.ACCENT_PURPLE).fontColor('#FFFFFF')
        .enabled(!this.uploading)
        .onClick((): void => { void this.upload(); })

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
    }
    .width('100%').padding(12)
  }
}
