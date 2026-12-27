// 证据交接签收（R16）：真实选图/拍照 → 交接物品编号（扫码/手输）与交出/接收方称谓 →
// 逐张按 PhotoTool 流程上传 kind='evidence'，meta.handover={codes,from,to,note,photo_role} →
// 全部完成显示交接摘要与每张照片 SHA256；离线自动进入待同步队列；不伪造签名图片。
import { common } from '@kit.AbilityKit';
import { promptAction } from '@kit.ArkUI';
import { scanBarcode, scanCore } from '@kit.ScanKit';
import { Theme } from '../theme/Theme';
import { presenceReporter } from '../common/PresenceReporter';
import { stepReporter } from '../common/StepReporter';
import {
  CaptureUploadReq,
  CaptureUploadResult,
  MediaPickResult,
  captureService
} from './CaptureService';
import {
  ImageQualityResult,
  addCodesFromInput,
  buildWatermarkText,
  formatBytes,
  formatDateTime,
  removeSealCode
} from './CapturePure';

interface HandoverPhoto {
  path: string;
  role: string;
  mime: string;
  size: number;
  sha256: string;
  status: string;
  done: boolean;
}

const HANDOVER_ROLES: string[] = ['物品照', '交出方证件', '接收方证件', '签名页'];

function errText(e: Object): string {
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

function nextRole(cur: string): string {
  for (let i: number = 0; i < HANDOVER_ROLES.length; i++) {
    if (HANDOVER_ROLES[i] === cur) {
      return HANDOVER_ROLES[(i + 1) % HANDOVER_ROLES.length];
    }
  }
  return HANDOVER_ROLES[0];
}

@Component
export struct HandoverTool {
  @Prop caseId: string = '';
  @Prop caseLabel: string = '';
  @Prop deviceName: string = '';
  onDone: () => void = (): void => {};
  @State private photos: HandoverPhoto[] = [];
  @State private currentRole: string = '物品照';
  @State private codes: string[] = [];
  @State private codeInput: string = '';
  @State private fromLabel: string = '';
  @State private toLabel: string = '';
  @State private note: string = '';
  @State private busy: boolean = false;
  @State private uploading: boolean = false;
  @State private notice: string = '';
  @State private error: string = '';
  @State private summaryLines: string[] = [];
  @State private summaryHashLines: string[] = [];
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
      this.error = `初始化采集服务失败：${errText(e as Object)}`;
      return false;
    }
  }

  private previewUri(path: string): string {
    if (path.length === 0) {
      return '';
    }
    return path.startsWith('file://') ? path : `file://${path}`;
  }

  private async pickPhotos(): Promise<void> {
    if (this.busy) {
      return;
    }
    if (!(await this.ensureReady())) {
      return;
    }
    this.busy = true;
    this.error = '';
    this.notice = '请选择交接照片（可多选）…';
    try {
      const list: MediaPickResult[] = await captureService.pickImagesFromGallery(6);
      let added: number = 0;
      for (const r of list) {
        if (r.cancelled) {
          if (r.message.length > 0) {
            this.error = r.message;
          }
          continue;
        }
        const next: HandoverPhoto[] = this.photos.slice();
        next.push({
          path: r.path, role: this.currentRole, mime: r.mime, size: r.size,
          sha256: '', status: '待上传', done: false
        });
        this.photos = next;
        added++;
      }
      if (added > 0) {
        this.notice = `已添加 ${added} 张照片（当前角色：${this.currentRole}；点击角色可切换）`;
      } else if (this.error.length === 0) {
        this.notice = '未选择照片';
      }
    } catch (e) {
      this.error = `选择照片失败：${errText(e as Object)}`;
    } finally {
      this.busy = false;
    }
  }

  private async takePhoto(): Promise<void> {
    if (this.busy) {
      return;
    }
    if (!(await this.ensureReady())) {
      return;
    }
    this.busy = true;
    this.error = '';
    this.notice = '正在打开系统相机…';
    try {
      const r: MediaPickResult = await captureService.capturePhotoByCamera();
      if (r.cancelled) {
        if (r.message.length > 0) {
          this.error = r.message;
        }
        this.notice = '';
        return;
      }
      const next: HandoverPhoto[] = this.photos.slice();
      next.push({
        path: r.path, role: this.currentRole, mime: r.mime, size: r.size,
        sha256: '', status: '待上传', done: false
      });
      this.photos = next;
      this.notice = `已拍摄 1 张（${this.currentRole}）`;
    } catch (e) {
      this.error = `相机拍照失败：${errText(e as Object)}`;
      this.notice = '';
    } finally {
      this.busy = false;
    }
  }

  private cyclePhotoRole(idx: number): void {
    if (idx < 0 || idx >= this.photos.length) {
      return;
    }
    const next: HandoverPhoto[] = [];
    for (let i: number = 0; i < this.photos.length; i++) {
      const p: HandoverPhoto = this.photos[i];
      if (i === idx && !p.done) {
        next.push({
          path: p.path, role: nextRole(p.role), mime: p.mime, size: p.size,
          sha256: p.sha256, status: p.status, done: p.done
        });
      } else {
        next.push(p);
      }
    }
    this.photos = next;
  }

  private removePhoto(idx: number): void {
    if (idx < 0 || idx >= this.photos.length) {
      return;
    }
    const next: HandoverPhoto[] = [];
    for (let i: number = 0; i < this.photos.length; i++) {
      if (i !== idx) {
        next.push(this.photos[i]);
      }
    }
    this.photos = next;
    this.notice = `已移除照片，剩余 ${next.length} 张`;
  }

  private addCodeInput(): void {
    const before: number = this.codes.length;
    const next: string[] = addCodesFromInput(this.codes, this.codeInput);
    this.codes = next;
    this.codeInput = '';
    this.notice = next.length > before ? `已添加物品编号，共 ${next.length} 个` : '未新增（内容为空或重复）';
  }

  private removeCode(code: string): void {
    this.codes = removeSealCode(this.codes, code);
    this.notice = `已删除编号，剩余 ${this.codes.length} 个`;
  }

  private async scanCode(): Promise<void> {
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
        this.error = '当前设备不支持系统默认扫码（ScanKit），请手动输入物品编号';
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
        this.notice = '';
        return;
      }
      const before: number = this.codes.length;
      const next: string[] = addCodesFromInput(this.codes, val);
      this.codes = next;
      this.notice = next.length > before ? `已扫码添加物品编号：${val}` : `编号已存在（自动去重）：${val}`;
    } catch (e) {
      const msg: string = errText(e as Object);
      const cancel: boolean = msg.indexOf('cancel') >= 0 || msg.indexOf('1000500002') >= 0;
      this.error = cancel ? '已取消扫码' : `系统扫码失败：${msg}（可手动输入物品编号）`;
      this.notice = '';
    } finally {
      this.busy = false;
    }
  }

  private setPhotoResult(idx: number, sha: string, status: string, done: boolean): void {
    if (idx < 0 || idx >= this.photos.length) {
      return;
    }
    const next: HandoverPhoto[] = [];
    for (let i: number = 0; i < this.photos.length; i++) {
      const p: HandoverPhoto = this.photos[i];
      if (i === idx) {
        next.push({
          path: p.path, role: p.role, mime: p.mime, size: p.size,
          sha256: sha.length > 0 ? sha : p.sha256, status: status, done: done
        });
      } else {
        next.push(p);
      }
    }
    this.photos = next;
  }

  private async uploadAll(): Promise<void> {
    if (this.uploading) {
      return;
    }
    if (!(await this.ensureReady())) {
      return;
    }
    this.error = '';
    this.notice = '';
    if (this.caseId.trim().length === 0) {
      this.error = '请先在采集中心顶部选择关联案件';
      return;
    }
    if (this.photos.length === 0) {
      this.error = '请先选择或拍摄交接照片（物品照/双方证件/签名页）';
      return;
    }
    if (this.codes.length === 0) {
      this.error = '请先扫码或输入交接物品编号';
      return;
    }
    if (this.fromLabel.trim().length === 0 || this.toLabel.trim().length === 0) {
      this.error = '请填写交出方与接收方称谓';
      return;
    }
    this.uploading = true;
    const dev: string = this.deviceName.length > 0 ? this.deviceName : captureService.getDeviceModel();
    const total: number = this.photos.length;
    let okCount: number = 0;
    let queuedCount: number = 0;
    let failCount: number = 0;
    const hashLines: string[] = [];
    const dstart: Record<string, Object> = {};
    dstart['photos'] = total;
    dstart['codes'] = this.codes.length;
    stepReporter.step('handover', 'upload_started', this.caseId, this.caseLabel, 'started', dstart);
    try {
      for (let i: number = 0; i < total; i++) {
        const cur: HandoverPhoto = this.photos[i];
        if (cur.done) {
          hashLines.push(`${cur.role} · ${formatBytes(cur.size)} · SHA256 ${cur.sha256} · ${cur.status}`);
          // 需人工处理不算已上传成功
          if (cur.status.indexOf('待同步') >= 0 || cur.status.indexOf('需人工处理') >= 0) {
            queuedCount++;
          } else {
            okCount++;
          }
          continue;
        }
        this.notice = `正在处理第 ${i + 1}/${total} 张（${cur.role}）…`;
        let sha: string = cur.sha256;
        if (sha.length !== 64) {
          try {
            sha = await captureService.sha256File(cur.path);
          } catch (e) {
            this.setPhotoResult(i, '', `本地错误：SHA256 失败 ${errText(e as Object)}`, false);
            failCount++;
            continue;
          }
        }
        let qualityText: string = '';
        let quality: ImageQualityResult | null = null;
        try {
          quality = await captureService.analyzeImageQuality(cur.path);
          qualityText = quality.ok ? quality.summary : `质量分析失败：${quality.error}`;
        } catch (e) {
          quality = null;
          qualityText = '质量分析异常';
        }
        const now: number = Date.now();
        const title: string = `证据交接-${cur.role} ${formatDateTime(now)}`;
        const wm: string = buildWatermarkText(this.caseLabel.length > 0 ? this.caseLabel : this.caseId,
          title, formatDateTime(now), dev);
        const handover: Record<string, Object> = {
          'codes': this.codes.slice(),
          'from': this.fromLabel.trim(),
          'to': this.toLabel.trim(),
          'note': this.note.trim(),
          'photo_role': cur.role,
          'photo_index': i + 1,
          'photo_total': total
        };
        const meta: Record<string, Object> = {
          'capture_type': '证据交接',
          'handover': handover,
          'watermark_text': wm,
          'device': dev,
          'source': 'harmony',
          'quality_summary': qualityText
        };
        if (quality !== null && quality.ok) {
          meta['brightness'] = quality.brightness;
          meta['sharpness'] = quality.sharpness;
          meta['width'] = quality.width;
          meta['height'] = quality.height;
        }
        captureService.applyTimeMeta(meta);
        const req: CaptureUploadReq = {
          caseId: this.caseId.trim(),
          kind: 'evidence',
          title: title,
          localPath: cur.path,
          mime: cur.mime.length > 0 ? cur.mime : captureService.mimeOfFile(cur.path),
          fileName: captureService.fileNameOf(cur.path),
          meta: meta,
          sha256: sha,
          clientId: `cap_${now}_${Math.floor(Math.random() * 1000000)}_ho${i + 1}`
        };
        try {
          const r: CaptureUploadResult = await captureService.uploadCapture(req);
          if (r.ok) {
            this.setPhotoResult(i, r.sha256.length === 64 ? r.sha256 : sha,
              `已上传${r.code.length > 0 ? ' · ' + r.code : ''}${r.evidenceId.length > 0 ? ' · 证物 ' + r.evidenceId : ''}`, true);
            hashLines.push(`${cur.role} · ${formatBytes(cur.size)} · SHA256 ${sha} · 已上传${r.evidenceId.length > 0 ? ' · 证物 ' + r.evidenceId : ''}`);
            okCount++;
          } else if (r.queued) {
            this.setPhotoResult(i, sha, r.status === 'failed_manual' ? `需人工处理：${r.message}` : `待同步：${r.message}`, true);
            hashLines.push(`${cur.role} · ${formatBytes(cur.size)} · SHA256 ${sha} · ${r.status === 'failed_manual' ? '需人工处理' : '待同步'}`);
            queuedCount++;
          } else {
            this.setPhotoResult(i, sha, `失败：${r.message}`, false);
            failCount++;
          }
        } catch (e) {
          this.setPhotoResult(i, sha, `上传异常：${errText(e as Object)}`, false);
          failCount++;
        }
      }
      const summary: string[] = [
        `交接双方：${this.fromLabel.trim()} → ${this.toLabel.trim()}`,
        `交接物品编号（${this.codes.length}）：${this.codes.join('、')}`,
        `照片 ${total} 张：已上传 ${okCount} · 待同步 ${queuedCount} · 失败 ${failCount}`,
        `附注：${this.note.trim().length > 0 ? this.note.trim() : '无'}`
      ];
      this.summaryLines = summary;
      this.summaryHashLines = hashLines;
      if (failCount === 0) {
        this.notice = queuedCount > 0 ? `交接照片已完成（${queuedCount} 张离线待同步）` : '交接照片已全部上传，可查看下方交接摘要与哈希';
        presenceReporter.setDetail({
          'tool': 'handover', 'handover_photos': total, 'handover_codes': this.codes.length,
          'handover_state': queuedCount > 0 ? 'queued' : 'done'
        });
        promptAction.showToast({ message: '证据交接照片已记录' });
      } else {
        this.error = `有 ${failCount} 张照片未完成，请查看每张状态后重试`;
      }
      const dres: Record<string, Object> = {};
      dres['total'] = total;
      dres['ok'] = okCount;
      dres['queued'] = queuedCount;
      dres['failed'] = failCount;
      stepReporter.step('handover', 'uploaded', this.caseId, this.caseLabel,
        failCount === 0 ? (queuedCount > 0 ? 'queued' : 'ok') : 'failed', dres);
    } finally {
      this.uploading = false;
    }
  }

  build() {
    Column({ space: 10 }) {
      Row({ space: 8 }) {
        Text('证据交接').fontSize(18).fontWeight(FontWeight.Bold).fontColor(Theme.TEXT_PRIMARY).layoutWeight(1)
        Text('返回采集中心').fontSize(11).fontColor(Theme.QUANTUM_BLUE).onClick((): void => { this.onDone(); })
      }.width('100%')
      Text(this.caseId.length > 0 ? `关联案件：${this.caseLabel.length > 0 ? this.caseLabel : this.caseId}` : '未选择案件：请返回采集中心顶部选择案件')
        .fontSize(11).fontColor(this.caseId.length > 0 ? Theme.TEXT_SECONDARY : Theme.WARNING).width('100%')

      Column({ space: 6 }) {
        Text(`当前照片角色：${this.currentRole}（新选照片按此角色标记，点击已选照片角色可切换）`)
          .fontSize(11).fontColor(Theme.TEXT_SECONDARY).width('100%')
        Flex({ wrap: FlexWrap.Wrap, alignItems: ItemAlign.Center }) {
          ForEach(HANDOVER_ROLES, (r: string) => {
            Text(r).fontSize(11)
              .fontColor(this.currentRole === r ? '#FFFFFF' : Theme.TEXT_PRIMARY)
              .backgroundColor(this.currentRole === r ? Theme.QUANTUM_BLUE : Theme.GLASS_STRONG)
              .padding({ left: 8, right: 8, top: 5, bottom: 5 }).borderRadius(9)
              .margin({ right: 6, bottom: 6 })
              .onClick((): void => { this.currentRole = r; })
          }, (r: string) => r)
        }.width('100%')
        Row({ space: 8 }) {
          Button(this.busy ? '处理中…' : '相册多选照片').layoutWeight(1).height(40).type(ButtonType.Capsule)
            .backgroundColor(Theme.QUANTUM_BLUE).fontColor('#FFFFFF').fontSize(12)
            .enabled(!this.busy && !this.uploading)
            .onClick((): void => { void this.pickPhotos(); })
          Button(this.busy ? '处理中…' : '系统相机拍照').layoutWeight(1).height(40).type(ButtonType.Capsule)
            .backgroundColor(Theme.GLASS_STRONG).fontColor(Theme.TEXT_PRIMARY).fontSize(12)
            .enabled(!this.busy && !this.uploading)
            .onClick((): void => { void this.takePhoto(); })
        }.width('100%')
      }
      .width('100%').padding(10).backgroundColor(Theme.GLASS_CARD).borderRadius(12)
      .border({ width: 1, color: Theme.GLASS_BORDER })

      Column({ space: 6 }) {
        Text(`交接照片（${this.photos.length} 张）`).fontSize(12).fontWeight(FontWeight.Medium).fontColor(Theme.TEXT_PRIMARY).width('100%')
        if (this.photos.length === 0) {
          Text('尚未添加照片：请真实拍摄/选择物品照、双方证件或签名页').fontSize(10).fontColor(Theme.TEXT_TERTIARY).width('100%')
        }
        ForEach(this.photos, (p: HandoverPhoto, idx: number) => {
          Row({ space: 8 }) {
            Image(this.previewUri(p.path)).width(56).height(56).objectFit(ImageFit.Cover).borderRadius(8)
              .backgroundColor('#0B1220')
            Column({ space: 2 }) {
              Row({ space: 6 }) {
                Text(p.role).fontSize(11).fontColor('#FFFFFF').backgroundColor(Theme.QUANTUM_BLUE)
                  .padding({ left: 6, right: 6, top: 2, bottom: 2 }).borderRadius(6)
                  .onClick((): void => { this.cyclePhotoRole(idx); })
                Text(formatBytes(p.size)).fontSize(10).fontColor(Theme.TEXT_TERTIARY)
                Text(p.done ? '✓' : '').fontSize(11).fontColor(Theme.SUCCESS)
              }.width('100%')
              Text(p.status).fontSize(10)
                .fontColor(p.done ? Theme.SUCCESS : (p.status.indexOf('失败') >= 0 ? Theme.ERROR : Theme.TEXT_SECONDARY))
                .width('100%').maxLines(2).textOverflow({ overflow: TextOverflow.Ellipsis })
              if (p.sha256.length > 0) {
                Text(`SHA256 ${p.sha256.substring(0, 16)}…`).fontSize(9).fontColor(Theme.TEXT_TERTIARY).width('100%')
              }
            }.layoutWeight(1)
            if (!p.done) {
              Text('移除').fontSize(11).fontColor(Theme.ERROR)
                .onClick((): void => { this.removePhoto(idx); })
            }
          }
          .width('100%').padding({ top: 4, bottom: 4 })
        }, (p: HandoverPhoto, idx: number): string => `${idx}_${p.path}_${p.role}_${p.done}_${p.status}`)
      }
      .width('100%').padding(10).backgroundColor(Theme.GLASS_CARD).borderRadius(12)
      .border({ width: 1, color: Theme.GLASS_BORDER })

      Column({ space: 6 }) {
        Text(`交接物品编号（${this.codes.length}）`).fontSize(12).fontWeight(FontWeight.Medium).fontColor(Theme.TEXT_PRIMARY).width('100%')
        Row({ space: 6 }) {
          Button(this.busy ? '扫码中…' : '扫码添加编号').layoutWeight(1).height(38).type(ButtonType.Capsule)
            .backgroundColor(Theme.QUANTUM_BLUE).fontColor('#FFFFFF').fontSize(12)
            .enabled(!this.busy && !this.uploading)
            .onClick((): void => { void this.scanCode(); })
          Button('手动添加').layoutWeight(1).height(38).type(ButtonType.Capsule)
            .backgroundColor(Theme.GLASS_STRONG).fontColor(Theme.TEXT_PRIMARY).fontSize(12)
            .enabled(!this.uploading)
            .onClick((): void => { this.addCodeInput(); })
        }.width('100%')
        TextInput({ placeholder: '手动输入物品编号（可逗号/空格分隔多个）', text: this.codeInput })
          .onChange((v: string): void => { this.codeInput = v; })
        if (this.codes.length === 0) {
          Text('尚未添加交接物品编号').fontSize(10).fontColor(Theme.TEXT_TERTIARY).width('100%')
        } else {
          ForEach(this.codes, (code: string, idx: number) => {
            Row({ space: 6 }) {
              Text(`${idx + 1}. ${code}`).fontSize(11).fontColor(Theme.TEXT_PRIMARY).layoutWeight(1)
              Text('删除').fontSize(10).fontColor(Theme.ERROR)
                .onClick((): void => { this.removeCode(code); })
            }.width('100%')
          }, (code: string, idx: number): string => `${code}_${idx}`)
        }
      }
      .width('100%').padding(10).backgroundColor(Theme.GLASS_CARD).borderRadius(12)
      .border({ width: 1, color: Theme.GLASS_BORDER })

      TextInput({ placeholder: '交出方称谓（必填），例如 民警张三', text: this.fromLabel })
        .onChange((v: string): void => { this.fromLabel = v; })
      TextInput({ placeholder: '接收方称谓（必填），例如 技术员李四', text: this.toLabel })
        .onChange((v: string): void => { this.toLabel = v; })
      TextInput({ placeholder: '交接附注（可选）', text: this.note })
        .onChange((v: string): void => { this.note = v; })

      Button(this.uploading ? '上传中…' : `逐张上传交接照片（kind=evidence，${this.photos.length} 张）`)
        .width('100%').height(44).type(ButtonType.Capsule)
        .backgroundColor(Theme.ACCENT_PURPLE).fontColor('#FFFFFF')
        .enabled(!this.uploading && !this.busy)
        .onClick((): void => { void this.uploadAll(); })

      if (this.notice.length > 0) {
        Text(this.notice).fontSize(11).fontColor(Theme.TEXT_SECONDARY).width('100%')
      }
      if (this.error.length > 0) {
        Text(this.error).fontSize(11).fontColor(Theme.ERROR).width('100%')
      }

      if (this.summaryLines.length > 0) {
        Column({ space: 4 }) {
          Text('证据交接摘要').fontSize(12).fontWeight(FontWeight.Bold).fontColor(Theme.TEXT_PRIMARY).width('100%')
          ForEach(this.summaryLines, (line: string, i: number) => {
            Text(line).fontSize(11).fontColor(Theme.TEXT_SECONDARY).width('100%')
              .maxLines(1).textOverflow({ overflow: TextOverflow.Ellipsis })
          }, (line: string, i: number): string => `s_${i}`)
          Text('照片哈希（SHA256）').fontSize(11).fontWeight(FontWeight.Medium).fontColor(Theme.TEXT_PRIMARY).width('100%')
          ForEach(this.summaryHashLines, (line: string, i: number) => {
            Text(line).fontSize(9).fontColor(Theme.TEXT_TERTIARY).width('100%')
              .maxLines(1).textOverflow({ overflow: TextOverflow.Ellipsis })
          }, (line: string, i: number): string => `h_${i}`)
        }
        .width('100%').padding(10).backgroundColor(Theme.GLASS_CARD).borderRadius(12)
        .border({ width: 1, color: Theme.GLASS_BORDER })
      }

      Text('说明：每张照片真实读取并计算 SHA256，上传 kind=evidence，meta.handover 记录编号/交出方/接收方/附注/照片角色；离线自动入待同步队列。')
        .fontSize(10).fontColor(Theme.TEXT_TERTIARY).width('100%')
    }
    .width('100%').padding(12)
  }
}
