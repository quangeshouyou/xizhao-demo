// 文档连拍成卷：连续拍照/相册多选 → 每页真实质量分析 → 列表排序/删除 →
// 真实解码重编码为 JPEG 并按页嵌入生成可打开的多页 PDF（纯函数构造 PDF，无外部依赖）→
// 上传 kind=document（application/pdf），meta.pages 记录每页原文件 sha256 与尺寸。
import { common } from '@kit.AbilityKit';
import { promptAction } from '@kit.ArkUI';
import { Theme } from '../theme/Theme';
import { stepReporter, refs1 } from '../common/StepReporter';
import {
  CaptureUploadReq,
  CaptureUploadResult,
  EncodedJpeg,
  MediaPickResult,
  UploadResultView,
  buildCaptureMeta,
  describeUploadResult,
  genClientId,
  captureService
} from './CaptureService';
import {
  ImageQualityResult,
  PdfPageInput,
  buildPdfFromJpegs,
  formatBytes,
  formatDateTime
} from './CapturePure';
import {
  DocUniformityResult,
  PERSPECTIVE_GUIDE_TEXT,
  QuadPoint,
  buildCornersMeta,
  isValidQuad,
  normalizeQuadCorners
} from './CaptureMultiPure';

interface DocPage {
  path: string;
  name: string;
  size: number;
  sha: string;
  qualityOk: boolean;
  qualityText: string;
  brightness: number;
  sharpness: number;
  uniformOk: boolean;
  uniformText: string;
  corners: QuadPoint[];
  cornersText: string;
  cornerW: number;
  cornerH: number;
}

@Component
export struct DocBatchTool {
  @Prop caseId: string = '';
  @Prop caseLabel: string = '';
  @Prop deviceName: string = '';
  onDone: () => void = (): void => {};
  @State private pages: DocPage[] = [];
  @State private title: string = '';
  @State private notice: string = '';
  @State private error: string = '';
  @State private adding: boolean = false;
  @State private building: boolean = false;
  @State private progressText: string = '';
  @State private uploading: boolean = false;
  @State private resultText: string = '';
  @State private resultOk: boolean = false;
  @State private resultWarn: boolean = false;
  @State private pendingDeletePage: number = -1;
  // ===== 四角校正记录（Canvas 叠加点选，桌面端后续透视校正） =====
  @State private cornerPage: number = -1;
  @State private cornerPath: string = '';
  @State private cornerImgW: number = 0;
  @State private cornerImgH: number = 0;
  @State private cornerPoints: QuadPoint[] = [];
  @State private cornerBoxW: number = 0;
  @State private cornerBoxH: number = 0;
  @State private cornerError: string = '';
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

  private thumbUri(path: string): string {
    return path.startsWith('file://') ? path : `file://${path}`;
  }

  private async buildPage(r: MediaPickResult): Promise<DocPage | null> {
    let sha: string = '';
    try {
      sha = await captureService.sha256File(r.path);
    } catch (e) {
      sha = '';
    }
    let qOk: boolean = false;
    let qText: string = '';
    let brightness: number = 0;
    let sharpness: number = 0;
    try {
      const q: ImageQualityResult = await captureService.analyzeImageQuality(r.path);
      qOk = q.ok;
      if (q.ok) {
        brightness = q.brightness;
        sharpness = q.sharpness;
        qText = q.warnings.length > 0 ? q.warnings.join('；') : `质量良好（亮度 ${q.brightness} / 清晰度 ${q.sharpness}）`;
      } else {
        qText = `质量分析失败：${q.error}`;
      }
    } catch (e) {
      qText = '质量分析异常';
    }
    let uniformOk: boolean = false;
    let uniformText: string = '';
    try {
      const u: DocUniformityResult = await captureService.analyzeDocumentUniformityForImage(r.path);
      uniformOk = u.ok;
      uniformText = u.ok ? u.summary : `均匀性分析失败：${u.error}`;
    } catch (e) {
      uniformText = '均匀性分析异常';
    }
    return {
      path: r.path, name: captureService.fileNameOf(r.path), size: r.size, sha: sha,
      qualityOk: qOk, qualityText: qText, brightness: brightness, sharpness: sharpness,
      uniformOk: uniformOk, uniformText: uniformText, corners: [], cornersText: '', cornerW: 0, cornerH: 0
    };
  }

  private async addFromCamera(): Promise<void> {
    if (this.adding || this.building || this.uploading) {
      return;
    }
    if (!(await this.ensureReady())) {
      return;
    }
    this.adding = true;
    this.error = '';
    this.notice = '正在打开系统相机拍摄文档页…';
    try {
      const r: MediaPickResult = await captureService.capturePhotoByCamera();
      if (r.cancelled) {
        if (r.message.length > 0) {
          this.error = r.message;
        }
        this.notice = '';
        return;
      }
      this.notice = '正在计算 SHA256 与页面质量…';
      const pg: DocPage | null = await this.buildPage(r);
      if (pg !== null) {
        this.pages = this.pages.concat([pg]);
        this.notice = `已添加第 ${this.pages.length} 页`;
        const dpg: Record<string, Object> = {};
        dpg['pages'] = this.pages.length;
        stepReporter.step('doc', 'page_added', this.caseId, this.caseLabel, 'ok', dpg, refs1('captureRef', pg.name));
      }
    } catch (e) {
      this.error = `添加页面失败：${JSON.stringify(e)}`;
    } finally {
      this.adding = false;
    }
  }

  private async addFromGallery(): Promise<void> {
    if (this.adding || this.building || this.uploading) {
      return;
    }
    if (!(await this.ensureReady())) {
      return;
    }
    this.adding = true;
    this.error = '';
    this.notice = '请从相册选择文档页（最多 9 张）…';
    try {
      const list: MediaPickResult[] = await captureService.pickImagesFromGallery(9);
      if (list.length === 0) {
        this.notice = '';
        return;
      }
      const added: DocPage[] = [];
      for (let i: number = 0; i < list.length; i++) {
        const r: MediaPickResult = list[i];
        if (r.cancelled) {
          if (r.message.length > 0) {
            this.error = r.message;
          }
          continue;
        }
        this.notice = `正在处理第 ${i + 1}/${list.length} 张…`;
        const pg: DocPage | null = await this.buildPage(r);
        if (pg !== null) {
          added.push(pg);
        }
      }
      if (added.length > 0) {
        this.pages = this.pages.concat(added);
        this.notice = `已添加 ${added.length} 页，共 ${this.pages.length} 页`;
        const dpg: Record<string, Object> = {};
        dpg['added'] = added.length;
        dpg['pages'] = this.pages.length;
        stepReporter.step('doc', 'pages_added', this.caseId, this.caseLabel, 'ok', dpg);
      }
    } catch (e) {
      this.error = `添加页面失败：${JSON.stringify(e)}`;
    } finally {
      this.adding = false;
    }
  }

  private movePage(index: number, delta: number): void {
    const to: number = index + delta;
    if (index < 0 || index >= this.pages.length || to < 0 || to >= this.pages.length) {
      return;
    }
    const arr: DocPage[] = this.pages.slice();
    const tmp: DocPage = arr[index];
    arr[index] = arr[to];
    arr[to] = tmp;
    this.pages = arr;
  }

  private removePage(index: number): void {
    if (index < 0 || index >= this.pages.length) {
      this.pendingDeletePage = -1;
      return;
    }
    const arr: DocPage[] = [];
    for (let i: number = 0; i < this.pages.length; i++) {
      if (i !== index) {
        arr.push(this.pages[i]);
      }
    }
    this.pages = arr;
    this.pendingDeletePage = -1;
    if (this.cornerPage === index) {
      this.cornerPage = -1;
    } else if (this.cornerPage > index) {
      this.cornerPage = this.cornerPage - 1;
    }
    this.notice = `已删除第 ${index + 1} 页，剩余 ${this.pages.length} 页`;
  }

  // ===== 四角校正记录 =====

  private async openCornerPicker(index: number): Promise<void> {
    if (index < 0 || index >= this.pages.length) {
      return;
    }
    const pg: DocPage = this.pages[index];
    this.cornerPage = index;
    this.cornerPath = pg.path;
    this.cornerPoints = pg.corners.slice();
    this.cornerError = '';
    if (pg.cornerW > 0 && pg.cornerH > 0) {
      this.cornerImgW = pg.cornerW;
      this.cornerImgH = pg.cornerH;
      return;
    }
    const dims: number[] = await captureService.imageDimensions(pg.path);
    this.cornerImgW = dims.length > 0 && dims[0] > 0 ? dims[0] : 0;
    this.cornerImgH = dims.length > 1 && dims[1] > 0 ? dims[1] : 0;
  }

  private cornerScale(): number {
    if (this.cornerImgW <= 0 || this.cornerImgH <= 0 || this.cornerBoxW <= 0 || this.cornerBoxH <= 0) {
      return 0;
    }
    return Math.min(this.cornerBoxW / this.cornerImgW, this.cornerBoxH / this.cornerImgH);
  }

  private cornerOffX(): number {
    const s: number = this.cornerScale();
    return Math.max(0, (this.cornerBoxW - this.cornerImgW * s) / 2);
  }

  private cornerOffY(): number {
    const s: number = this.cornerScale();
    return Math.max(0, (this.cornerBoxH - this.cornerImgH * s) / 2);
  }

  private cornerScreenX(p: QuadPoint): number {
    return this.cornerOffX() + p.x * this.cornerScale();
  }

  private cornerScreenY(p: QuadPoint): number {
    return this.cornerOffY() + p.y * this.cornerScale();
  }

  private onCornerClick(e: ClickEvent): void {
    const s: number = this.cornerScale();
    if (s <= 0) {
      this.cornerError = '图像尺寸未就绪，请稍后重试';
      return;
    }
    const px: number = (e.x - this.cornerOffX()) / s;
    const py: number = (e.y - this.cornerOffY()) / s;
    if (px < 0 || py < 0 || px > this.cornerImgW || py > this.cornerImgH) {
      this.cornerError = '请点击图片范围内的文书四角（图片黑边区域无效）';
      return;
    }
    if (this.cornerPoints.length >= 4) {
      this.cornerError = '已点选 4 个角点：可点“重选”或“保存四角记录”';
      return;
    }
    const p: QuadPoint = { x: Math.round(px * 100) / 100, y: Math.round(py * 100) / 100 };
    this.cornerPoints = this.cornerPoints.concat([p]);
    this.cornerError = '';
  }

  private resetCorners(): void {
    this.cornerPoints = [];
    this.cornerError = '';
  }

  private saveCorners(): void {
    if (this.cornerPage < 0 || this.cornerPage >= this.pages.length) {
      this.cornerPage = -1;
      return;
    }
    if (this.cornerImgW <= 0 || this.cornerImgH <= 0) {
      this.cornerError = '无法读取图像尺寸，不能记录四角坐标';
      return;
    }
    const chk = isValidQuad(this.cornerPoints, this.cornerImgW, this.cornerImgH);
    if (!chk.ok) {
      this.cornerError = chk.error;
      return;
    }
    const sorted: QuadPoint[] | null = normalizeQuadCorners(this.cornerPoints);
    if (sorted === null) {
      this.cornerError = '角点排序失败，请重选';
      return;
    }
    const arr: DocPage[] = this.pages.slice();
    const old: DocPage = arr[this.cornerPage];
    const updated: DocPage = {
      path: old.path, name: old.name, size: old.size, sha: old.sha, qualityOk: old.qualityOk,
      qualityText: old.qualityText, brightness: old.brightness, sharpness: old.sharpness,
      uniformOk: old.uniformOk, uniformText: old.uniformText,
      corners: sorted, cornersText: `四角已记录（TL/TR/BR/BL，${Math.round(this.cornerImgW)}×${Math.round(this.cornerImgH)}，桌面端透视校正）`,
      cornerW: this.cornerImgW, cornerH: this.cornerImgH
    };
    arr[this.cornerPage] = updated;
    this.pages = arr;
    const idx: number = this.cornerPage;
    this.cornerPage = -1;
    this.notice = `第 ${idx + 1} 页已记录四角坐标（perspective_candidate=true，由桌面端校正）`;
  }

  private clearPageCorners(index: number): void {
    if (index < 0 || index >= this.pages.length) {
      return;
    }
    const arr: DocPage[] = this.pages.slice();
    const old: DocPage = arr[index];
    const updated: DocPage = {
      path: old.path, name: old.name, size: old.size, sha: old.sha, qualityOk: old.qualityOk,
      qualityText: old.qualityText, brightness: old.brightness, sharpness: old.sharpness,
      uniformOk: old.uniformOk, uniformText: old.uniformText,
      corners: [], cornersText: '', cornerW: 0, cornerH: 0
    };
    arr[index] = updated;
    this.pages = arr;
    this.notice = `已清除第 ${index + 1} 页的四角记录`;
  }

  private async mergeAndUpload(): Promise<void> {
    if (this.uploading || this.building) {
      return;
    }
    if (!(await this.ensureReady())) {
      return;
    }
    if (this.caseId.trim().length === 0) {
      this.error = '请先在顶部选择关联案件';
      return;
    }
    if (this.pages.length === 0) {
      this.error = '请先添加至少一页文档';
      return;
    }
    this.building = true;
    this.uploading = true;
    this.error = '';
    this.resultText = '';
    const dpages: Record<string, Object> = {};
    dpages['pages'] = this.pages.length;
    stepReporter.step('doc', 'upload_started', this.caseId, this.caseLabel, 'started', dpages);
    try {
      const inputs: PdfPageInput[] = [];
      const pageMetas: Record<string, Object>[] = [];
      for (let i: number = 0; i < this.pages.length; i++) {
        const pg: DocPage = this.pages[i];
        this.progressText = `正在编码第 ${i + 1}/${this.pages.length} 页为 JPEG…`;
        const enc: EncodedJpeg = await captureService.encodeImageAsJpeg(pg.path, 2200);
        if (!enc.ok) {
          this.error = `第 ${i + 1} 页图像处理失败：${enc.error}`;
          this.progressText = '';
          this.building = false;
          this.uploading = false;
          return;
        }
        inputs.push({ jpeg: enc.jpeg, width: enc.width, height: enc.height });
        const pm: Record<string, Object> = {
          'index': i + 1,
          'source_file': pg.name,
          'sha256': pg.sha,
          'size': pg.size,
          'pdf_jpeg_width': enc.width,
          'pdf_jpeg_height': enc.height,
          'quality_ok': pg.qualityOk,
          'brightness': pg.brightness,
          'sharpness': pg.sharpness,
          'quality_text': pg.qualityText,
          'uniformity_ok': pg.uniformOk,
          'uniformity_text': pg.uniformText
        };
        if (pg.corners.length === 4 && pg.cornerW > 0 && pg.cornerH > 0) {
          const cmeta: Record<string, Object> = buildCornersMeta(pg.corners, pg.cornerW, pg.cornerH);
          const ckeys: string[] = Object.keys(cmeta);
          for (const ck of ckeys) {
            pm[ck] = cmeta[ck];
          }
        } else {
          pm['perspective_candidate'] = false;
        }
        pageMetas.push(pm);
      }
      let anyCorners: boolean = false;
      for (let i: number = 0; i < this.pages.length; i++) {
        if (this.pages[i].corners.length === 4) {
          anyCorners = true;
          break;
        }
      }
      this.progressText = `正在合成 ${inputs.length} 页 PDF…`;
      const pdfBytes: Uint8Array = buildPdfFromJpegs(inputs);
      if (pdfBytes.length < 100) {
        this.error = 'PDF 生成失败：内容为空';
        this.progressText = '';
        this.building = false;
        this.uploading = false;
        return;
      }
      const now: number = Date.now();
      const pdfName: string = `doc_${now}.pdf`;
      const pdfPath: string = `${captureService.mediaDir()}/${pdfName}`;
      captureService.writeBytesFile(pdfPath, pdfBytes);
      const pdfSha: string = await captureService.sha256File(pdfPath);
      const pdfSize: number = captureService.fileSize(pdfPath);
      this.building = false;
      this.progressText = `PDF 已生成：${formatBytes(pdfBytes.length)}（${inputs.length} 页）`;
      const title: string = this.title.trim().length > 0 ? this.title.trim() : `卷宗 ${formatDateTime(now)}`;
      const extra: Record<string, Object> = {
        'pages': pageMetas,
        'pdf_page_count': inputs.length,
        'merged_pdf': true,
        'merged_note': `已合并为 ${inputs.length} 页 PDF（A4 自适应嵌入每页图像）`,
        'perspective_candidate': anyCorners,
        'perspective_guide': true,
        'perspective_note': anyCorners ? '部分页面已记录四角坐标（corners），透视校正由桌面端完成' : '未记录四角；手机端仅提供透视引导与四角记录，不做透视校正',
        'pdf_size': pdfSize
      };
      const meta: Record<string, Object> = buildCaptureMeta(
        this.caseId, this.caseLabel, this.deviceName, title, '文书', now, extra);
      const req: CaptureUploadReq = {
        caseId: this.caseId.trim(),
        kind: 'document',
        title: title,
        localPath: pdfPath,
        mime: 'application/pdf',
        fileName: pdfName,
        meta: meta,
        sha256: pdfSha,
        clientId: genClientId()
      };
      this.notice = `正在上传 PDF（${formatBytes(pdfSize)}）…`;
      const r: CaptureUploadResult = await captureService.uploadCapture(req);
      const okText: string = `成卷上传成功：${inputs.length} 页 PDF${r.code.length > 0 ? ' · 编号 ' + r.code : ''}` +
        `${r.evidenceId.length > 0 ? ' · 证物 ' + r.evidenceId : ''}`;
      const view: UploadResultView = describeUploadResult(r, okText);
      this.resultOk = view.ok;
      this.resultWarn = view.warn;
      this.resultText = view.text;
      const rref: Record<string, string> = {};
      if (r.captureId.length > 0) { rref['captureId'] = r.captureId; } else { rref['taskId'] = req.clientId; }
      if (r.evidenceId.length > 0) { rref['evidenceRef'] = r.evidenceId; }
      const docres: Record<string, Object> = {};
      docres['pages'] = inputs.length;
      docres['status'] = r.status;
      stepReporter.step('doc', 'uploaded', this.caseId, this.caseLabel,
        r.ok ? 'ok' : (r.queued ? 'queued' : 'failed'), docres, rref);
      if (r.ok) {
        this.notice = `已上传 ${pdfName}（${formatBytes(pdfSize)}）`;
        promptAction.showToast({ message: `文档成卷已上传（${inputs.length} 页 PDF）` });
      } else if (r.queued) {
        this.notice = r.status === 'failed_manual' ? '服务端拒绝，已存为需人工处理' : 'PDF 已生成并加入待同步队列，联网后自动上传';
        promptAction.showToast({ message: view.toast });
      } else {
        promptAction.showToast({ message: view.toast });
      }
    } catch (e) {
      this.resultOk = false;
      this.resultWarn = false;
      this.resultText = `成卷异常：${JSON.stringify(e)}`;
      this.error = this.resultText;
      stepReporter.step('doc', 'uploaded', this.caseId, this.caseLabel, 'failed');
    } finally {
      this.building = false;
      this.uploading = false;
    }
  }

  private pageQualityColor(pg: DocPage): string {
    if (!pg.qualityOk) {
      return Theme.ERROR;
    }
    if (pg.qualityText.indexOf('质量良好') >= 0) {
      return Theme.SUCCESS;
    }
    return Theme.WARNING;
  }

  @Builder
  CornerPickerView() {
    Column({ space: 10 }) {
      Row({ space: 8 }) {
        Text(`四角校正记录 · 第 ${this.cornerPage + 1} 页`).fontSize(16).fontWeight(FontWeight.Bold)
          .fontColor(Theme.TEXT_PRIMARY).layoutWeight(1)
        Text('返回列表').fontSize(11).fontColor(Theme.QUANTUM_BLUE)
          .accessibilityText('返回页面列表')
          .onClick((): void => { this.cornerPage = -1; this.cornerError = ''; })
      }.width('100%')
      Text('在图上依次点选文书四角（顺序不限，保存时自动按左上/右上/右下/左下排序）；手机端仅记录角点坐标并与图片一并上传，透视校正由桌面端完成。')
        .fontSize(11).fontColor(Theme.TEXT_SECONDARY).width('100%')
      Text(`已点选 ${this.cornerPoints.length}/4 个角点${this.cornerImgW > 0 ? ` · 原图 ${Math.round(this.cornerImgW)}×${Math.round(this.cornerImgH)}` : ''}`)
        .fontSize(11).fontColor(this.cornerPoints.length === 4 ? Theme.SUCCESS : Theme.QUANTUM_BLUE).width('100%')

      Stack({ alignContent: Alignment.TopStart }) {
        Image(this.thumbUri(this.cornerPath))
          .width('100%').height(320).objectFit(ImageFit.Contain).backgroundColor('#0B1220').borderRadius(12)
        ForEach(this.cornerPoints, (p: QuadPoint, idx: number) => {
          Text(`${idx + 1}`).fontSize(11).fontColor('#FFFFFF')
            .width(24).height(24).textAlign(TextAlign.Center)
            .backgroundColor(Theme.ERROR).borderRadius(12)
            .position({ x: this.cornerScreenX(p) - 12, y: this.cornerScreenY(p) - 12 })
        }, (p: QuadPoint, idx: number): string => `${idx}_${p.x}_${p.y}`)
        Column()
          .width('100%').height(320)
          .backgroundColor('rgba(0,0,0,0.001)')
          .onClick((e: ClickEvent): void => { this.onCornerClick(e); })
      }
      .width('100%').height(320).borderRadius(12).clip(true)
      .onAreaChange((_o: Area, n: Area): void => {
        const w: number = parseFloat(n.width.toString());
        const h: number = parseFloat(n.height.toString());
        if (!isNaN(w) && w > 0) {
          this.cornerBoxW = w;
        }
        if (!isNaN(h) && h > 0) {
          this.cornerBoxH = h;
        }
      })

      if (this.cornerError.length > 0) {
        Text(this.cornerError).fontSize(11).fontColor(Theme.ERROR).width('100%')
      }
      Row({ space: 8 }) {
        Button('重选四角').layoutWeight(1).height(48).type(ButtonType.Capsule)
          .backgroundColor(Theme.GLASS_STRONG).fontColor(Theme.TEXT_PRIMARY).fontSize(12)
          .enabled(this.cornerPoints.length > 0)
          .accessibilityText('重选四角')
          .onClick((): void => { this.resetCorners(); })
        Button('保存四角记录').layoutWeight(1).height(48).type(ButtonType.Capsule)
          .backgroundColor(Theme.QUANTUM_BLUE).fontColor('#FFFFFF').fontSize(12)
          .enabled(this.cornerPoints.length === 4)
          .accessibilityText('保存四角记录')
          .onClick((): void => { this.saveCorners(); })
      }.width('100%')
      Text('提示：四角应落在文书纸张四边角上，包含完整边缘；记录后桌面端可据此做透视校正。')
        .fontSize(9).fontColor(Theme.TEXT_TERTIARY).width('100%')
    }.width('100%')
  }

  build() {
    Scroll() {
      Column({ space: 10 }) {
        Row({ space: 8 }) {
          Text(this.cornerPage >= 0 ? '文书透视校正采集' : '文档连拍成卷').fontSize(18).fontWeight(FontWeight.Bold)
            .fontColor(Theme.TEXT_PRIMARY).layoutWeight(1)
          Text('返回采集中心').fontSize(11).fontColor(Theme.QUANTUM_BLUE)
            .accessibilityText('返回采集中心')
            .onClick((): void => { this.onDone(); })
        }.width('100%')
        Text(this.caseId.length > 0 ? `关联案件：${this.caseLabel.length > 0 ? this.caseLabel : this.caseId}` : '未选择案件：请返回采集中心顶部选择案件')
          .fontSize(11).fontColor(this.caseId.length > 0 ? Theme.TEXT_SECONDARY : Theme.WARNING).width('100%')

        if (this.cornerPage >= 0) {
          this.CornerPickerView()
        } else {
          Column({ space: 4 }) {
            Text(PERSPECTIVE_GUIDE_TEXT).fontSize(11).fontColor(Theme.TEXT_PRIMARY).width('100%')
            Text('每页自动计算亮度均匀性/反光启发式质量建议；可点“四角校正”在图上点选 4 角记录 corners，连同页面一起上传（meta.pages[].corners），由桌面端后续透视校正（手机端不做透视映射）。')
              .fontSize(9).fontColor(Theme.TEXT_TERTIARY).width('100%')
          }
          .width('100%').padding(10).backgroundColor(Theme.GLASS_CARD).borderRadius(12)
          .border({ width: 1, color: Theme.GLASS_BORDER })

          Row({ space: 8 }) {
            Button(this.adding ? '处理中…' : '拍照添加页').layoutWeight(1).height(48).type(ButtonType.Capsule)
              .backgroundColor(Theme.QUANTUM_BLUE).fontColor('#FFFFFF').fontSize(12)
              .enabled(!this.adding && !this.building && !this.uploading)
              .accessibilityText('拍照添加文档页')
              .onClick((): void => { void this.addFromCamera(); })
            Button(this.adding ? '处理中…' : '相册多选添加').layoutWeight(1).height(48).type(ButtonType.Capsule)
              .backgroundColor(Theme.GLASS_STRONG).fontColor(Theme.TEXT_PRIMARY).fontSize(12)
              .enabled(!this.adding && !this.building && !this.uploading)
              .accessibilityText('从相册多选添加文档页')
              .onClick((): void => { void this.addFromGallery(); })
          }.width('100%')

          if (this.pages.length === 0) {
            Text('暂无页面：连续拍照或从相册多选文档页，可排序/删除后合并为一卷 PDF。')
              .fontSize(11).fontColor(Theme.TEXT_TERTIARY).width('100%')
          } else {
            Text(`共 ${this.pages.length} 页（按顺序合并）`).fontSize(11).fontColor(Theme.TEXT_SECONDARY).width('100%')
            ForEach(this.pages, (pg: DocPage, idx: number) => {
              Column({ space: 4 }) {
                Row({ space: 8 }) {
                  Image(this.thumbUri(pg.path))
                    .width(58).height(58).objectFit(ImageFit.Cover).borderRadius(8)
                  Column({ space: 2 }) {
                    Text(`第 ${idx + 1} 页 · ${pg.name}`).fontSize(11).fontColor(Theme.TEXT_PRIMARY).width('100%')
                      .maxLines(1).textOverflow({ overflow: TextOverflow.Ellipsis })
                    Text(`${formatBytes(pg.size)} · SHA ${pg.sha.length > 0 ? pg.sha.substring(0, 10) + '…' : '失败'}`)
                      .fontSize(9).fontColor(Theme.TEXT_TERTIARY).width('100%')
                    Text(pg.qualityText).fontSize(10).fontColor(this.pageQualityColor(pg)).width('100%')
                    Text(`均匀性：${pg.uniformText}`).fontSize(9)
                      .fontColor(pg.uniformOk && pg.uniformText.indexOf('亮度均匀（') === 0 ? Theme.SUCCESS : Theme.WARNING).width('100%')
                    if (pg.corners.length === 4) {
                      Text(`✓ ${pg.cornersText}`).fontSize(9).fontColor(Theme.SUCCESS).width('100%')
                    }
                  }.layoutWeight(1)
                  Text('↑').fontSize(14).fontColor(idx === 0 ? Theme.TEXT_TERTIARY : Theme.QUANTUM_BLUE)
                    .width(40).height(44).textAlign(TextAlign.Center)
                    .accessibilityText(`上移第 ${idx + 1} 页`)
                    .onClick((): void => { this.movePage(idx, -1); })
                  Text('↓').fontSize(14).fontColor(idx === this.pages.length - 1 ? Theme.TEXT_TERTIARY : Theme.QUANTUM_BLUE)
                    .width(40).height(44).textAlign(TextAlign.Center)
                    .accessibilityText(`下移第 ${idx + 1} 页`)
                    .onClick((): void => { this.movePage(idx, 1); })
                  Text('删').fontSize(12).fontColor(Theme.ERROR)
                    .width(44).height(44).textAlign(TextAlign.Center)
                    .accessibilityText(`删除第 ${idx + 1} 页`)
                    .onClick((): void => { this.pendingDeletePage = idx; })
                }.width('100%')
                Row({ space: 8 }) {
                  Text(pg.corners.length === 4 ? '重选四角校正' : '四角校正记录')
                    .fontSize(11).fontColor(Theme.QUANTUM_BLUE)
                    .height(44).padding({ left: 8, right: 8 }).textAlign(TextAlign.Center)
                    .accessibilityText(`第 ${idx + 1} 页四角校正记录`)
                    .onClick((): void => { void this.openCornerPicker(idx); })
                  if (pg.corners.length === 4) {
                    Text('清除四角').fontSize(11).fontColor(Theme.ERROR)
                      .height(44).padding({ left: 8, right: 8 }).textAlign(TextAlign.Center)
                      .accessibilityText(`清除第 ${idx + 1} 页四角记录`)
                      .onClick((): void => { this.clearPageCorners(idx); })
                  }
                }.width('100%')
                if (this.pendingDeletePage === idx) {
                  Column({ space: 4 }) {
                    Text(`确认删除第 ${idx + 1} 页文档？此操作不可撤销`).fontSize(11).fontColor(Theme.WARNING).width('100%')
                    Row({ space: 8 }) {
                      Button('取消').layoutWeight(1).height(48).type(ButtonType.Capsule)
                        .backgroundColor(Theme.GLASS_STRONG).fontColor(Theme.TEXT_PRIMARY).fontSize(12)
                        .onClick((): void => { this.pendingDeletePage = -1; })
                      Button('确认删除').layoutWeight(1).height(48).type(ButtonType.Capsule)
                        .backgroundColor(Theme.ERROR).fontColor('#FFFFFF').fontSize(12)
                        .accessibilityText('确认删除页面')
                        .onClick((): void => { this.removePage(idx); })
                    }.width('100%')
                  }.width('100%').padding(8).backgroundColor('rgba(239,68,68,0.08)').borderRadius(8)
                }
              }
              .width('100%').padding(8).backgroundColor(Theme.GLASS_CARD).borderRadius(12)
              .border({ width: 1, color: Theme.GLASS_BORDER })
            }, (pg: DocPage, idx: number): string => `${idx}_${pg.path}_${pg.sha}_${pg.corners.length}_${pg.uniformText}_${this.pendingDeletePage}`)
          }

          TextInput({ placeholder: '卷宗名称（标题），例如 现场勘验笔录卷', text: this.title })
            .onChange((v: string): void => { this.title = v; })
          Button(this.building ? '正在生成 PDF…' : (this.uploading ? '上传中…' : `合并为 PDF 并上传（${this.pages.length} 页）`))
            .width('100%').height(48).type(ButtonType.Capsule)
            .backgroundColor(Theme.ACCENT_PURPLE).fontColor('#FFFFFF')
            .enabled(!this.building && !this.uploading && this.pages.length > 0)
            .accessibilityText('合并为 PDF 并上传')
            .onClick((): void => { void this.mergeAndUpload(); })
        }

        if (this.progressText.length > 0) {
          Text(this.progressText).fontSize(11).fontColor(Theme.QUANTUM_BLUE).width('100%')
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
    .width('100%').height('100%')
  }
}
