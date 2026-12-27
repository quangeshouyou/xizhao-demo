// 物证微距组照：引导拍摄 3-6 张（编号照 / 比例尺照 / 多角度 2-4 张 / 色卡可选），
// 每张使用现有 PhotoTool 同源质量分析，记录角色与类别推荐，校验组照完整性；
// 每张独立上传 kind=evidence，meta.micro 同 group_id 并携带 shots 完整清单与 scale_present。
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
  MICRO_MAX,
  MICRO_MIN,
  MICRO_ROLES,
  MicroShotMeta,
  MicroValidation,
  buildMicroMeta,
  isMicroRole,
  microRoleLabel,
  newMicroGroupId,
  recommendedMicroRole,
  validateMicroShots
} from './CaptureMultiPure';

interface MicroShot {
  path: string;
  name: string;
  size: number;
  sha: string;
  role: string;
  category: string;
  qualityOk: boolean;
  qualityText: string;
  uploaded: boolean;
  queued: boolean;
  statusText: string;
}

const MICRO_CATEGORIES: string[] = ['物证', '细目照', '其他'];

@Component
export struct MicroTool {
  @Prop caseId: string = '';
  @Prop caseLabel: string = '';
  @Prop deviceName: string = '';
  onDone: () => void = (): void => {};
  @State private shots: MicroShot[] = [];
  @State private groupId: string = '';
  @State private currentRole: string = 'id';
  @State private category: string = '物证';
  @State private recommendedCat: string = '物证';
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
      this.groupId = newMicroGroupId(Date.now(), Math.floor(Math.random() * 1000000));
    }
    return this.groupId;
  }

  private roleList(): MicroShotMeta[] {
    const out: MicroShotMeta[] = [];
    for (let i: number = 0; i < this.shots.length; i++) {
      const s: MicroShot = this.shots[i];
      out.push({ role: s.role, file_name: s.name, sha256: s.sha, quality_ok: s.qualityOk });
    }
    return out;
  }

  private currentValidation(): MicroValidation {
    return validateMicroShots(this.roleList());
  }

  private validationText(): string {
    const v: MicroValidation = this.currentValidation();
    if (v.ok) {
      const warn: string = v.warnings.length > 0 ? `（${v.warnings.join('；')}）` : '';
      return `组照完整：编号 ${v.count_id} · 比例尺 ${v.count_scale} · 多角度 ${v.count_angle} · 色卡 ${v.count_colorcard}${warn}`;
    }
    return `未完成：${v.errors.join('；')}`;
  }

  private suggestNext(): void {
    const rec: string = recommendedMicroRole(this.roleList());
    if (rec.length > 0) {
      this.currentRole = rec;
    }
  }

  private recommendCategory(): void {
    // 类别推荐：默认物证；如多数照片质量警告偏离则建议细目照
    let bad: number = 0;
    for (let i: number = 0; i < this.shots.length; i++) {
      if (!this.shots[i].qualityOk) {
        bad++;
      }
    }
    if (this.shots.length > 0 && bad * 2 > this.shots.length) {
      this.recommendedCat = '细目照';
    } else {
      this.recommendedCat = '物证';
    }
  }

  private async addShot(fromCamera: boolean): Promise<void> {
    if (this.adding || this.uploading) {
      return;
    }
    if (!(await this.ensureReady())) {
      return;
    }
    if (this.shots.length >= MICRO_MAX) {
      this.error = `物证微距最多 ${MICRO_MAX} 张，请删除多余照片或开始上传`;
      return;
    }
    if (!isMicroRole(this.currentRole)) {
      this.currentRole = 'id';
    }
    this.adding = true;
    this.error = '';
    this.resultText = '';
    this.notice = fromCamera ? '请靠近物证保持稳定拍摄（微距/稳定）…' : '请选择微距照片…';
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
          const base: string = `亮度 ${q.brightness} / 清晰度 ${q.sharpness}`;
          qText = q.warnings.length > 0 ? `${q.warnings.join('；')}（${base}）` : `质量良好（${base}）`;
        } else {
          qText = `质量分析失败：${q.error}`;
        }
      } catch (e) {
        qText = '质量分析异常';
      }
      const shot: MicroShot = {
        path: r.path,
        name: captureService.fileNameOf(r.path),
        size: r.size,
        sha: sha,
        role: this.currentRole,
        category: this.category,
        qualityOk: qOk,
        qualityText: qText,
        uploaded: false,
        queued: false,
        statusText: '未上传'
      };
      this.shots = this.shots.concat([shot]);
      this.ensureGroup();
      this.recommendCategory();
      const beforeRole: string = this.currentRole;
      this.suggestNext();
      this.notice = `已添加第 ${this.shots.length} 张（${microRoleLabel(beforeRole)}），建议下一张：${microRoleLabel(this.currentRole)}；微距拍摄请保持稳定并避免反光`;
    } catch (e) {
      this.error = `添加微距照片失败：${JSON.stringify(e)}`;
    } finally {
      this.adding = false;
    }
  }

  private changeRole(index: number): void {
    if (index < 0 || index >= this.shots.length) {
      return;
    }
    const cur: string = this.shots[index].role;
    const pos: number = MICRO_ROLES.indexOf(cur);
    const next: string = MICRO_ROLES[(pos + 1) % MICRO_ROLES.length];
    const arr: MicroShot[] = this.shots.slice();
    const old: MicroShot = arr[index];
    const changed: MicroShot = {
      path: old.path, name: old.name, size: old.size, sha: old.sha, role: next, category: old.category,
      qualityOk: old.qualityOk, qualityText: old.qualityText, uploaded: old.uploaded, queued: old.queued,
      statusText: old.statusText
    };
    arr[index] = changed;
    this.shots = arr;
    this.notice = `第 ${index + 1} 张角色改为 ${microRoleLabel(next)}`;
  }

  private moveShot(index: number, delta: number): void {
    const to: number = index + delta;
    if (index < 0 || index >= this.shots.length || to < 0 || to >= this.shots.length) {
      return;
    }
    const arr: MicroShot[] = this.shots.slice();
    const tmp: MicroShot = arr[index];
    arr[index] = arr[to];
    arr[to] = tmp;
    this.shots = arr;
  }

  private confirmDelete(index: number): void {
    if (index < 0 || index >= this.shots.length) {
      this.pendingDelete = -1;
      return;
    }
    const arr: MicroShot[] = [];
    for (let i: number = 0; i < this.shots.length; i++) {
      if (i !== index) {
        arr.push(this.shots[i]);
      }
    }
    this.shots = arr;
    this.pendingDelete = -1;
    this.resultText = '';
    this.recommendCategory();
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
    const v: MicroValidation = this.currentValidation();
    if (!v.ok) {
      this.error = `微距组照未完整：${v.errors.join('；')}`;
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
    dstart['scalePresent'] = v.scale_present;
    stepReporter.step('micro', 'upload_started', this.caseId, this.caseLabel, 'started', dstart,
      refs1('taskId', gid));
    try {
      // 上传前补齐 SHA
      for (let i: number = 0; i < total; i++) {
        if (this.shots[i].sha.length !== 64) {
          try {
            this.shots[i].sha = await captureService.sha256File(this.shots[i].path);
          } catch (e) { /* 保持空 */ }
        }
      }
      // 以最新 SHA 生成完整 shots 清单
      const allMeta: MicroShotMeta[] = [];
      for (let i: number = 0; i < total; i++) {
        const s: MicroShot = this.shots[i];
        const roleMeta: MicroShotMeta = { role: s.role, file_name: s.name, sha256: s.sha, quality_ok: s.qualityOk };
        allMeta.push(roleMeta);
      }
      for (let i: number = 0; i < total; i++) {
        const cur: MicroShot = this.shots[i];
        // 重试时跳过已成功/已入队的张，避免同组重复上传
        if (cur.uploaded) {
          if (cur.queued) {
            queuedCount++;
          } else {
            okCount++;
          }
          continue;
        }
        this.progressText = `正在上传第 ${i + 1}/${total} 张（${microRoleLabel(cur.role)}）…`;
        const now: number = Date.now();
        const baseTitle: string = this.title.trim().length > 0 ? this.title.trim() : '物证微距';
        const shotTitle: string = `${baseTitle} ${i + 1}/${total}（${microRoleLabel(cur.role)}）`;
        const device: string = this.deviceName.length > 0 ? this.deviceName : captureService.getDeviceModel();
        const cat: string = cur.category.length > 0 ? cur.category : this.category;
        const meta: Record<string, Object> = {
          'capture_type': cat,
          'category': cat,
          'device': device,
          'source': 'harmony',
          'watermark_text': buildWatermarkText(this.caseLabel.length > 0 ? this.caseLabel : this.caseId,
            shotTitle, formatDateTime(now), device),
          'quality_ok': cur.qualityOk,
          'quality_text': cur.qualityText,
          'guide': '物证微距：编号照 + 比例尺同框 + 多角度 2-4 张（色卡可选）；保持稳定、避免反光'
        };
        const microFields: Record<string, Object> = buildMicroMeta(gid, allMeta, i);
        const mkeys: string[] = Object.keys(microFields);
        for (const mk of mkeys) {
          meta[mk] = microFields[mk];
        }
        meta['scale_present'] = v.scale_present;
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
          kind: 'evidence',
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
            cur.statusText = `已上传${r.code.length > 0 ? ' · ' + r.code : ''}${r.evidenceId.length > 0 ? ' · 证物 ' + r.evidenceId : ''}`;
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
        this.resultText = `微距组 ${gid} 已提交：共 ${total} 张（直传 ${okCount} 张${queuedCount > 0 ? '，待同步 ' + queuedCount + ' 张' : ''}），` +
          `比例尺 ${v.scale_present ? '已入镜' : '缺失'}；kind=evidence，meta.micro 含完整 shots 清单`;
        promptAction.showToast({ message: `微距组已提交（${total} 张）` });
      } else {
        this.resultOk = false;
        this.resultWarn = okCount + queuedCount > 0;
        this.resultText = `微距组 ${gid} 部分失败：成功 ${okCount + queuedCount}/${total}，失败 ${failCount}，可再次上传重试`;
        promptAction.showToast({ message: `微距上传：失败 ${failCount} 张` });
      }
      const dres: Record<string, Object> = {};
      dres['total'] = total;
      dres['ok'] = okCount;
      dres['queued'] = queuedCount;
      dres['failed'] = failCount;
      stepReporter.step('micro', 'uploaded', this.caseId, this.caseLabel,
        failCount === 0 ? (queuedCount > 0 ? 'queued' : 'ok') : 'failed', dres, refs1('taskId', gid));
    } catch (e) {
      this.resultOk = false;
      this.resultWarn = false;
      this.resultText = `微距上传异常：${JSON.stringify(e)}`;
      this.error = this.resultText;
      stepReporter.step('micro', 'uploaded', this.caseId, this.caseLabel, 'failed', undefined,
        refs1('taskId', gid));
    } finally {
      this.uploading = false;
      this.progressText = '';
    }
  }

  build() {
    Column({ space: 10 }) {
      Row({ space: 8 }) {
        Text('物证微距组照').fontSize(18).fontWeight(FontWeight.Bold).fontColor(Theme.TEXT_PRIMARY).layoutWeight(1)
        Text('返回采集中心').fontSize(11).fontColor(Theme.QUANTUM_BLUE)
          .accessibilityText('返回采集中心')
          .onClick((): void => { this.onDone(); })
      }.width('100%')
      Text(this.caseId.length > 0 ? `关联案件：${this.caseLabel.length > 0 ? this.caseLabel : this.caseId}` : '未选择案件：请返回采集中心顶部选择案件')
        .fontSize(11).fontColor(this.caseId.length > 0 ? Theme.TEXT_SECONDARY : Theme.WARNING).width('100%')

      Column({ space: 4 }) {
        Text(`引导：共 ${MICRO_MIN}-${MICRO_MAX} 张：编号照 1 张 + 比例尺/标尺同框 1 张 + 多角度 2-4 张 + 色卡可选 1 张。`)
          .fontSize(11).fontColor(Theme.TEXT_PRIMARY).width('100%')
        Text('微距拍摄请保持稳定、避免反光；每张自动做亮度/清晰度质量分析。')
          .fontSize(10).fontColor(Theme.TEXT_SECONDARY).width('100%')
        Text(this.validationText()).fontSize(11)
          .fontColor(this.currentValidation().ok ? Theme.SUCCESS : Theme.WARNING).width('100%')
      }
      .width('100%').padding(10).backgroundColor(Theme.GLASS_CARD).borderRadius(12)
      .border({ width: 1, color: Theme.GLASS_BORDER })

      Text('当前拍摄角色（点击切换）').fontSize(11).fontColor(Theme.TEXT_SECONDARY).width('100%')
      Flex({ wrap: FlexWrap.Wrap, alignItems: ItemAlign.Center }) {
        ForEach(MICRO_ROLES, (role: string) => {
          Text(microRoleLabel(role))
            .fontSize(11)
            .fontColor(this.currentRole === role ? '#FFFFFF' : Theme.TEXT_PRIMARY)
            .backgroundColor(this.currentRole === role ? Theme.QUANTUM_BLUE : Theme.GLASS_STRONG)
            .padding({ left: 10, right: 10, top: 8, bottom: 8 })
            .borderRadius(10)
            .margin({ right: 6, bottom: 6 })
            .accessibilityText(`选择角色 ${microRoleLabel(role)}`)
            .onClick((): void => { this.currentRole = role; })
        }, (role: string) => role)
      }.width('100%')

      Text(`类别（推荐：${this.recommendedCat}）`).fontSize(11).fontColor(Theme.TEXT_SECONDARY).width('100%')
      Flex({ wrap: FlexWrap.Wrap, alignItems: ItemAlign.Center }) {
        ForEach(MICRO_CATEGORIES, (cat: string) => {
          Text(cat === this.recommendedCat ? `${cat}·推荐` : cat)
            .fontSize(11)
            .fontColor(this.category === cat ? '#FFFFFF' : Theme.TEXT_PRIMARY)
            .backgroundColor(this.category === cat ? Theme.QUANTUM_BLUE : Theme.GLASS_STRONG)
            .padding({ left: 10, right: 10, top: 8, bottom: 8 })
            .borderRadius(10)
            .margin({ right: 6, bottom: 6 })
            .onClick((): void => { this.category = cat; })
        }, (cat: string) => cat)
      }.width('100%')

      Row({ space: 8 }) {
        Button(this.adding ? '处理中…' : `拍照添加（${microRoleLabel(this.currentRole)}）`).layoutWeight(1).height(48).type(ButtonType.Capsule)
          .backgroundColor(Theme.QUANTUM_BLUE).fontColor('#FFFFFF').fontSize(12)
          .enabled(!this.adding && !this.uploading && this.shots.length < MICRO_MAX)
          .accessibilityText('拍照添加微距照片')
          .onClick((): void => { void this.addShot(true); })
        Button(this.adding ? '处理中…' : '相册添加').layoutWeight(1).height(48).type(ButtonType.Capsule)
          .backgroundColor(Theme.GLASS_STRONG).fontColor(Theme.TEXT_PRIMARY).fontSize(12)
          .enabled(!this.adding && !this.uploading && this.shots.length < MICRO_MAX)
          .accessibilityText('从相册添加微距照片')
          .onClick((): void => { void this.addShot(false); })
      }.width('100%')

      if (this.shots.length > 0) {
        Text(`已添加 ${this.shots.length}/${MICRO_MAX} 张 · 组 ID：${this.groupId}`)
          .fontSize(11).fontColor(Theme.TEXT_SECONDARY).width('100%')
        ForEach(this.shots, (shot: MicroShot, idx: number) => {
          Column({ space: 4 }) {
            Row({ space: 8 }) {
              Image(this.thumbUri(shot.path))
                .width(58).height(58).objectFit(ImageFit.Cover).borderRadius(8)
              Column({ space: 2 }) {
                Text(`第 ${idx + 1} 张 · ${microRoleLabel(shot.role)} · ${shot.name}`).fontSize(11)
                  .fontColor(Theme.TEXT_PRIMARY).width('100%')
                  .maxLines(1).textOverflow({ overflow: TextOverflow.Ellipsis })
                Text(`${formatBytes(shot.size)} · ${shot.category} · SHA ${shot.sha.length > 0 ? shot.sha.substring(0, 10) + '…' : '失败'}`)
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
              Text('切换角色').fontSize(11).fontColor(Theme.QUANTUM_BLUE)
                .height(44).padding({ left: 8, right: 8 }).textAlign(TextAlign.Center)
                .accessibilityText(`切换第 ${idx + 1} 张角色`)
                .onClick((): void => { this.changeRole(idx); })
              Blank()
              Text('删除').fontSize(12).fontColor(Theme.ERROR)
                .width(56).height(44).textAlign(TextAlign.Center)
                .accessibilityText(`删除第 ${idx + 1} 张`)
                .onClick((): void => { this.pendingDelete = idx; })
            }.width('100%')
            if (this.pendingDelete === idx) {
              Column({ space: 4 }) {
                Text(`确认删除第 ${idx + 1} 张微距照片？此操作不可撤销`).fontSize(11).fontColor(Theme.WARNING).width('100%')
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
        }, (shot: MicroShot, idx: number): string => `${idx}_${shot.path}_${shot.role}_${shot.uploaded}_${shot.statusText}_${this.pendingDelete}`)
      } else {
        Text('暂无照片：按角色引导添加 3-6 张（编号/比例尺/多角度/色卡）。').fontSize(11).fontColor(Theme.TEXT_TERTIARY).width('100%')
      }

      TextInput({ placeholder: '微距组标题（可选），例如 客厅提取烟蒂微距', text: this.title })
        .onChange((v: string): void => { this.title = v; })

      Button(this.uploading ? '上传中…' : `上传微距组（${this.shots.length} 张，kind=evidence）`)
        .width('100%').height(48).type(ButtonType.Capsule)
        .backgroundColor(Theme.ACCENT_PURPLE).fontColor('#FFFFFF')
        .enabled(!this.uploading && !this.adding && this.currentValidation().ok)
        .accessibilityText('上传微距组照')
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
