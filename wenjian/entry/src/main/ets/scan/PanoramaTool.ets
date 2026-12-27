// 多角度照片（引导式多图）：本工具仅引导拍摄 3-8 张普通照片并逐张上传，
// 手机端不做图像拼接（无端侧拼接能力），拼接由桌面端完成。
// 每张独立上传 kind=photo，meta.panorama 同 group_id（最后一张 complete=true），
// 完成后提示组 id 与张数。capture_type 仍为「全景照」以兼容检查表计数。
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
  ImageQualityResult,
  buildWatermarkText,
  formatBytes,
  formatDateTime
} from './CapturePure';
import {
  PANORAMA_MAX,
  PANORAMA_MIN,
  buildPanoramaMeta,
  newPanoramaGroupId,
  panoramaGuideStep,
  validatePanoramaCount
} from './CaptureMultiPure';

interface PanoShot {
  path: string;
  name: string;
  size: number;
  sha: string;
  qualityOk: boolean;
  qualityText: string;
  uploaded: boolean;
  queued: boolean;
  statusText: string;
}

@Component
export struct PanoramaTool {
  @Prop caseId: string = '';
  @Prop caseLabel: string = '';
  @Prop deviceName: string = '';
  onDone: () => void = (): void => {};
  @State private shots: PanoShot[] = [];
  @State private groupId: string = '';
  @State private title: string = '';
  @State private notice: string = '';
  @State private error: string = '';
  @State private adding: boolean = false;
  @State private uploading: boolean = false;
  @State private progressText: string = '';
  @State private resultText: string = '';
  @State private resultOk: boolean = false;
  @State private resultWarn: boolean = false;
  @State private pendingDelete: number = -1;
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

  private ensureGroup(): string {
    if (this.groupId.length === 0) {
      this.groupId = newPanoramaGroupId(Date.now(), Math.floor(Math.random() * 1000000));
    }
    return this.groupId;
  }

  private guideText(): string {
    const total: number = Math.max(PANORAMA_MIN, Math.min(PANORAMA_MAX, this.shots.length + 1));
    return panoramaGuideStep(this.shots.length, total);
  }

  private async addShot(fromCamera: boolean): Promise<void> {
    if (this.adding || this.uploading) {
      return;
    }
    if (!(await this.ensureReady())) {
      return;
    }
    if (this.shots.length >= PANORAMA_MAX) {
      this.error = `多角度照片最多 ${PANORAMA_MAX} 张，请先删除多余照片或开始上传`;
      return;
    }
    this.adding = true;
    this.error = '';
    this.resultText = '';
    this.notice = fromCamera ? '正在打开系统相机…' : '请选择照片…';
    try {
      const r: MediaPickResult = fromCamera
        ? await captureService.capturePhotoByCamera()
        : await captureService.pickImageFromGallery();
      if (r.cancelled) {
        if (r.message.length > 0) {
          this.error = r.message;
        }
        this.notice = '';
        return;
      }
      this.notice = '正在计算 SHA256 与质量分析…';
      let sha: string = '';
      try {
        sha = await captureService.sha256File(r.path);
      } catch (e) {
        sha = '';
      }
      let qOk: boolean = false;
      let qText: string = '';
      try {
        const q: ImageQualityResult = await captureService.analyzeImageQuality(r.path);
        qOk = q.ok;
        if (q.ok) {
          qText = q.warnings.length > 0 ? q.warnings.join('；') : `质量良好（亮度 ${q.brightness} / 清晰度 ${q.sharpness}）`;
        } else {
          qText = `质量分析失败：${q.error}`;
        }
      } catch (e) {
        qText = '质量分析异常';
      }
      const shot: PanoShot = {
        path: r.path,
        name: captureService.fileNameOf(r.path),
        size: r.size,
        sha: sha,
        qualityOk: qOk,
        qualityText: qText,
        uploaded: false,
        queued: false,
        statusText: '未上传'
      };
      this.shots = this.shots.concat([shot]);
      this.ensureGroup();
      this.notice = `已添加第 ${this.shots.length} 张${this.shots.length < PANORAMA_MIN ? `（还差 ${PANORAMA_MIN - this.shots.length} 张）` : ''}`;
    } catch (e) {
      this.error = `添加照片失败：${JSON.stringify(e)}`;
    } finally {
      this.adding = false;
    }
  }

  private moveShot(index: number, delta: number): void {
    const to: number = index + delta;
    if (index < 0 || index >= this.shots.length || to < 0 || to >= this.shots.length) {
      return;
    }
    const arr: PanoShot[] = this.shots.slice();
    const tmp: PanoShot = arr[index];
    arr[index] = arr[to];
    arr[to] = tmp;
    this.shots = arr;
    this.notice = `已调整顺序：第 ${index + 1} 张 ↔ 第 ${to + 1} 张`;
  }

  private askDelete(index: number): void {
    if (index < 0 || index >= this.shots.length) {
      return;
    }
    this.pendingDelete = index;
  }

  private confirmDelete(index: number): void {
    if (index < 0 || index >= this.shots.length) {
      this.pendingDelete = -1;
      return;
    }
    const arr: PanoShot[] = [];
    for (let i: number = 0; i < this.shots.length; i++) {
      if (i !== index) {
        arr.push(this.shots[i]);
      }
    }
    this.shots = arr;
    this.pendingDelete = -1;
    this.resultText = '';
    this.notice = `已删除第 ${index + 1} 张，剩余 ${this.shots.length} 张`;
  }

  private async uploadGroup(): Promise<void> {
    if (this.uploading || this.adding) {
      return;
    }
    if (!(await this.ensureReady())) {
      return;
    }
    if (this.caseId.trim().length === 0) {
      this.error = '请先在采集中心顶部选择关联案件';
      return;
    }
    const check = validatePanoramaCount(this.shots.length);
    if (!check.ok) {
      this.error = check.message;
      return;
    }
    const gid: string = this.ensureGroup();
    const total: number = this.shots.length;
    this.uploading = true;
    this.error = '';
    this.resultText = '';
    let okCount: number = 0;
    let queuedCount: number = 0;
    let failCount: number = 0;
    const dstart: Record<string, Object> = {};
    dstart['shots'] = total;
    stepReporter.step('panorama', 'upload_started', this.caseId, this.caseLabel, 'started', dstart,
      refs1('taskId', gid));
    try {
      for (let i: number = 0; i < total; i++) {
        const cur: PanoShot = this.shots[i];
        // 重试时跳过已成功/已入队的张，避免重复上传造成同组重复记录
        if (cur.uploaded) {
          if (cur.queued) {
            queuedCount++;
          } else {
            okCount++;
          }
          continue;
        }
        this.progressText = `正在上传第 ${i + 1}/${total} 张…`;
        if (cur.sha.length !== 64) {
          try {
            cur.sha = await captureService.sha256File(cur.path);
          } catch (e) {
            cur.sha = '';
          }
        }
        const now: number = Date.now();
        const baseTitle: string = this.title.trim().length > 0 ? this.title.trim() : '现场多角度照片';
        const shotTitle: string = `${baseTitle} ${i + 1}/${total}`;
        const device: string = this.deviceName.length > 0 ? this.deviceName : captureService.getDeviceModel();
        const meta: Record<string, Object> = {
          'capture_type': '全景照',
          'device': device,
          'source': 'harmony',
          'watermark_text': buildWatermarkText(this.caseLabel.length > 0 ? this.caseLabel : this.caseId,
            shotTitle, formatDateTime(now), device)
        };
        const panoFields: Record<string, Object> = buildPanoramaMeta(gid, i + 1, total);
        const pkeys: string[] = Object.keys(panoFields);
        for (const pk of pkeys) {
          meta[pk] = panoFields[pk];
        }
        meta['panorama_position'] = `${i + 1}/${total}`;
        meta['panorama_complete'] = i + 1 === total;
        if (cur.qualityOk) {
          meta['quality_ok'] = true;
          meta['quality_text'] = cur.qualityText;
        } else {
          meta['quality_ok'] = false;
          meta['quality_text'] = cur.qualityText;
        }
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
          kind: 'photo',
          title: shotTitle,
          localPath: cur.path,
          mime: captureService.mimeOfFile(cur.path),
          fileName: cur.name,
          meta: meta,
          sha256: cur.sha,
          clientId: `cap_${now}_${Math.floor(Math.random() * 1000000)}`
        };
        try {
          const r: CaptureUploadResult = await captureService.uploadCapture(req);
          if (r.ok) {
            cur.uploaded = true;
            cur.queued = false;
            cur.statusText = `已上传${r.code.length > 0 ? ' · ' + r.code : ''}`;
            okCount++;
          } else if (r.queued) {
            cur.uploaded = true;
            cur.queued = true;
            cur.statusText = r.status === 'failed_manual' ? '需人工处理' : '待同步队列';
            queuedCount++;
          } else {
            cur.uploaded = false;
            cur.queued = false;
            cur.statusText = `失败：${r.message}`;
            failCount++;
          }
        } catch (e) {
          cur.uploaded = false;
          cur.queued = false;
          cur.statusText = `异常：${JSON.stringify(e)}`;
          failCount++;
        }
        this.shots = this.shots.slice();
      }
      if (failCount === 0) {
        this.resultOk = queuedCount === 0;
        this.resultWarn = queuedCount > 0;
        this.resultText = `多角度照片组 ${gid} 已提交：共 ${total} 张（直传 ${okCount} 张${queuedCount > 0 ? '，待同步 ' + queuedCount + ' 张' : ''}）；` +
          `每张为普通照片（kind=photo）独立上传且同 group_id，最后一张已标记 complete=true。本机不做拼接，拼接由桌面端按顺序完成（重叠约 30%）。`;
        promptAction.showToast({ message: `多角度照片组已提交（${total} 张）` });
      } else {
        this.resultOk = false;
        this.resultWarn = okCount + queuedCount > 0;
        this.resultText = `多角度照片组 ${gid} 部分失败：成功 ${okCount + queuedCount}/${total} 张，失败 ${failCount} 张，可再次点击上传（同 group_id 幂等重试）`;
        promptAction.showToast({ message: `多角度照片上传：失败 ${failCount} 张` });
      }
      const dres: Record<string, Object> = {};
      dres['total'] = total;
      dres['ok'] = okCount;
      dres['queued'] = queuedCount;
      dres['failed'] = failCount;
      stepReporter.step('panorama', 'uploaded', this.caseId, this.caseLabel,
        failCount === 0 ? (queuedCount > 0 ? 'queued' : 'ok') : 'failed', dres, refs1('taskId', gid));
    } catch (e) {
      this.resultOk = false;
      this.resultWarn = false;
      this.resultText = `多角度照片上传异常：${JSON.stringify(e)}`;
      this.error = this.resultText;
      stepReporter.step('panorama', 'uploaded', this.caseId, this.caseLabel, 'failed', undefined,
        refs1('taskId', gid));
    } finally {
      this.uploading = false;
      this.progressText = '';
    }
  }

  build() {
    Column({ space: 10 }) {
      Row({ space: 8 }) {
        Text('多角度照片（拼接由桌面端完成）').fontSize(16).fontWeight(FontWeight.Bold).fontColor(Theme.TEXT_PRIMARY).layoutWeight(1)
        Text('返回采集中心').fontSize(11).fontColor(Theme.QUANTUM_BLUE)
          .accessibilityText('返回采集中心')
          .onClick((): void => { this.onDone(); })
      }.width('100%')
      Text(this.caseId.length > 0 ? `关联案件：${this.caseLabel.length > 0 ? this.caseLabel : this.caseId}` : '未选择案件：请返回采集中心顶部选择案件')
        .fontSize(11).fontColor(this.caseId.length > 0 ? Theme.TEXT_SECONDARY : Theme.WARNING).width('100%')

      Column({ space: 4 }) {
        Text(`引导：共需 ${PANORAMA_MIN}-${PANORAMA_MAX} 张普通照片；水平移动手机，每张与上一张重叠约 30%，保持水平稳定。`)
          .fontSize(11).fontColor(Theme.TEXT_PRIMARY).width('100%')
        Text(this.shots.length >= PANORAMA_MAX ? `已达上限 ${PANORAMA_MAX} 张` : this.guideText())
          .fontSize(11).fontColor(Theme.QUANTUM_BLUE).width('100%')
        Text('说明：本工具仅引导逐张拍摄并上传普通照片（kind=photo，同 group_id）；手机端不做全景拼接，拼接由桌面端完成。')
          .fontSize(9).fontColor(Theme.TEXT_TERTIARY).width('100%')
      }
      .width('100%').padding(10).backgroundColor(Theme.GLASS_CARD).borderRadius(12)
      .border({ width: 1, color: Theme.GLASS_BORDER })

      Row({ space: 8 }) {
        Button(this.adding ? '处理中…' : '拍照添加').layoutWeight(1).height(48).type(ButtonType.Capsule)
          .backgroundColor(Theme.QUANTUM_BLUE).fontColor('#FFFFFF').fontSize(12)
          .enabled(!this.adding && !this.uploading && this.shots.length < PANORAMA_MAX)
          .accessibilityText('拍照添加一张多角度照片')
          .onClick((): void => { void this.addShot(true); })
        Button(this.adding ? '处理中…' : '相册添加').layoutWeight(1).height(48).type(ButtonType.Capsule)
          .backgroundColor(Theme.GLASS_STRONG).fontColor(Theme.TEXT_PRIMARY).fontSize(12)
          .enabled(!this.adding && !this.uploading && this.shots.length < PANORAMA_MAX)
          .accessibilityText('从相册添加一张多角度照片')
          .onClick((): void => { void this.addShot(false); })
      }.width('100%')

      if (this.shots.length > 0) {
        Text(`已添加 ${this.shots.length}/${PANORAMA_MAX} 张 · 组 ID：${this.groupId}`)
          .fontSize(11).fontColor(Theme.TEXT_SECONDARY).width('100%')
        ForEach(this.shots, (shot: PanoShot, idx: number) => {
          Column({ space: 4 }) {
            Row({ space: 8 }) {
              Image(this.thumbUri(shot.path))
                .width(58).height(58).objectFit(ImageFit.Cover).borderRadius(8)
              Column({ space: 2 }) {
                Text(`第 ${idx + 1} 张 · ${shot.name}`).fontSize(11).fontColor(Theme.TEXT_PRIMARY).width('100%')
                  .maxLines(1).textOverflow({ overflow: TextOverflow.Ellipsis })
                Text(`${formatBytes(shot.size)} · SHA ${shot.sha.length > 0 ? shot.sha.substring(0, 10) + '…' : '失败'}`)
                  .fontSize(9).fontColor(Theme.TEXT_TERTIARY).width('100%')
                Text(shot.qualityText).fontSize(10)
                  .fontColor(shot.qualityOk ? Theme.SUCCESS : Theme.WARNING).width('100%')
                  .maxLines(2).textOverflow({ overflow: TextOverflow.Ellipsis })
                Text(shot.statusText).fontSize(9)
                  .fontColor(shot.queued ? Theme.WARNING : (shot.uploaded ? Theme.SUCCESS : Theme.TEXT_TERTIARY)).width('100%')
              }.layoutWeight(1)
            }.width('100%')
            Row({ space: 6 }) {
              Text('↑').fontSize(14).fontColor(idx === 0 ? Theme.TEXT_TERTIARY : Theme.QUANTUM_BLUE)
                .width(44).height(44).textAlign(TextAlign.Center)
                .accessibilityText(`上移第 ${idx + 1} 张`)
                .onClick((): void => { this.moveShot(idx, -1); })
              Text('↓').fontSize(14).fontColor(idx === this.shots.length - 1 ? Theme.TEXT_TERTIARY : Theme.QUANTUM_BLUE)
                .width(44).height(44).textAlign(TextAlign.Center)
                .accessibilityText(`下移第 ${idx + 1} 张`)
                .onClick((): void => { this.moveShot(idx, 1); })
              Blank()
              Text('删除').fontSize(12).fontColor(Theme.ERROR)
                .width(56).height(44).textAlign(TextAlign.Center)
                .accessibilityText(`删除第 ${idx + 1} 张`)
                .onClick((): void => { this.askDelete(idx); })
            }.width('100%')
            if (this.pendingDelete === idx) {
              Column({ space: 4 }) {
                Text(`确认删除第 ${idx + 1} 张照片？此操作不可撤销`).fontSize(11).fontColor(Theme.WARNING).width('100%')
                Row({ space: 8 }) {
                  Button('取消').layoutWeight(1).height(44).type(ButtonType.Capsule)
                    .backgroundColor(Theme.GLASS_STRONG).fontColor(Theme.TEXT_PRIMARY).fontSize(12)
                    .onClick((): void => { this.pendingDelete = -1; })
                  Button('确认删除').layoutWeight(1).height(44).type(ButtonType.Capsule)
                    .backgroundColor(Theme.ERROR).fontColor('#FFFFFF').fontSize(12)
                    .accessibilityText('确认删除照片')
                    .onClick((): void => { this.confirmDelete(idx); })
                }.width('100%')
              }.width('100%').padding(8).backgroundColor('rgba(239,68,68,0.08)').borderRadius(8)
            }
          }
          .width('100%').padding(8).backgroundColor(Theme.GLASS_CARD).borderRadius(12)
          .border({ width: 1, color: Theme.GLASS_BORDER })
        }, (shot: PanoShot, idx: number): string => `${idx}_${shot.path}_${shot.uploaded}_${shot.statusText}_${this.pendingDelete}`)
      } else {
        Text('暂无照片：请按引导逐张拍照或从相册添加（3-8 张）。').fontSize(11).fontColor(Theme.TEXT_TERTIARY).width('100%')
      }

      TextInput({ placeholder: '标题（可选），例如 现场客厅多角度', text: this.title })
        .onChange((v: string): void => { this.title = v; })

      Button(this.uploading ? '上传中…' : `上传多角度照片（${this.shots.length} 张，kind=photo）`)
        .width('100%').height(48).type(ButtonType.Capsule)
        .backgroundColor(Theme.ACCENT_PURPLE).fontColor('#FFFFFF')
        .enabled(!this.uploading && !this.adding && this.shots.length >= PANORAMA_MIN && this.shots.length <= PANORAMA_MAX)
        .accessibilityText('上传多角度照片到桌面')
        .onClick((): void => { void this.uploadGroup(); })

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
}
