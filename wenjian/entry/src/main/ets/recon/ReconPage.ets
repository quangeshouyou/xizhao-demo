// 三维现场页：仅端侧 3DGS 扫描（SpatialReconKit / Scan3DPage）+ 现场空间标注（桌面 Agent 同步）。
// 仅保留端侧扫描与空间标注，不包含外部提交、任务轮询、资产下载与回传逻辑。
import { common } from '@kit.AbilityKit';
import { promptAction } from '@kit.ArkUI';
import { Theme } from '../theme/Theme';
import { Scan3DPage } from '../scan/Scan3DPage';
import { syncQueue } from '../data/SyncQueue';
import { agentRepo } from './../agent/AgentRepository';
import { eventBus, Topics } from '../common/EventBus';
import { NAV_TAB_SETTINGS } from '../common/PresenceLogic';
import { presenceReporter } from '../common/PresenceReporter';
import {
  DEFAULT_AGENT_BASE_URL,
  EvidenceOption,
  SCENE_ANNOTATION_KINDS,
  SceneAnnotation,
  SceneAnnotationDraft,
  SceneAnnotationKindOption,
  agentAnnotationService,
  annotationErrorMessage,
  annotationKindColor,
  annotationKindLabel,
  clamp01,
  formatAnnotationTime
} from './SceneAnnotations';

@Component
export struct ReconPage {
  @State private caseRef: string = '';
  @State private error: string = '';

  // Agent 标注服务与空间标注
  @State private agentBaseUrl: string = DEFAULT_AGENT_BASE_URL;
  @State private agentToken: string = '';
  @State private agentConfigured: boolean = true;
  @State private agentNotice: string = '';
  @State private annotations: SceneAnnotation[] = [];
  @State private showNativeScan: boolean = false;
  @State private annotationsCaseId: string = '';
  @State private annotationsLoading: boolean = false;
  @State private annotationsError: string = '';
  @State private annotationsHint: string = '';

  // 新增标注表单
  @State private annoKind: string = 'evidence';
  @State private annoKindMenu: boolean = false;
  @State private annoLabel: string = '';
  @State private annoNote: string = '';
  @State private annoX: number = 0.5;
  @State private annoY: number = 0.5;
  @State private annoZ: number = 0.5;
  @State private annoEvidenceId: string = '';
  @State private evidenceOptions: EvidenceOption[] = [];
  @State private evidenceLoading: boolean = false;
  @State private annoSubmitting: boolean = false;
  @State private annoFormError: string = '';
  @State private annoFormNotice: string = '';

  private inited: boolean = false;

  aboutToAppear(): void {
    if (presenceReporter.getPage() === 'recon') {
      presenceReporter.setActivity('recon');
    }
    this.init();
  }

  aboutToDisappear(): void {
    // 仅端侧扫描与标注，无需停止轮询
  }

  private async init(): Promise<void> {
    if (this.inited) {
      return;
    }
    try {
      const ctx: common.UIAbilityContext = getContext(this) as common.UIAbilityContext;
      try {
        await agentRepo.ensureInit(ctx);
      } catch (ae) { /* 令牌配置读取失败不阻塞页面 */ }
      await agentAnnotationService.ensureInit(ctx);
      this.agentBaseUrl = agentAnnotationService.getBaseUrl();
      this.agentToken = agentAnnotationService.getSyncToken();
      this.agentConfigured = this.agentBaseUrl.trim().length > 0;
      this.inited = true;
    } catch (e) {
      this.error = `初始化标注配置失败：${annotationErrorMessage(e as Object)}`;
    }
  }

  // ===== Agent 空间标注（真实 HTTP 同步） =====

  private openUnifiedSettings(): void {
    eventBus.emit(Topics.NAV_TAB, { tab: NAV_TAB_SETTINGS });
    eventBus.emit(Topics.SETTINGS_FOCUS, { group: 'sync' });
  }

  private async saveAgentConfig(): Promise<void> {
    this.agentNotice = '';
    const url: string = this.agentBaseUrl.trim();
    const lower: string = url.toLowerCase();
    if (url.length > 0 && !lower.startsWith('http://') && !lower.startsWith('https://')) {
      this.agentNotice = 'Agent 标注服务地址必须以 http:// 或 https:// 开头';
      return;
    }
    await agentAnnotationService.saveConfig(url, this.agentToken);
    this.agentBaseUrl = agentAnnotationService.getBaseUrl();
    this.agentToken = agentAnnotationService.getSyncToken();
    this.agentConfigured = this.agentBaseUrl.trim().length > 0;
    this.agentNotice = this.agentConfigured ? 'Agent 标注服务配置已保存' : '已清除 Agent 标注服务地址';
    promptAction.showToast({ message: this.agentNotice });
    // 统一配置已写回 agentRepo（触发事件），这里再确保队列立即冲刷一次
    await syncQueue.refreshAfterConfigChange();
    if (this.agentConfigured && this.caseRef.trim().length > 0) {
      this.refreshAnnotations();
      this.loadEvidenceOptions();
    }
  }

  private onCaseRefChange(v: string): void {
    this.caseRef = v;
    if (v.trim() !== this.annotationsCaseId) {
      this.annotations = [];
      this.annotationsCaseId = '';
      this.evidenceOptions = [];
      this.evidenceLoading = false;
      this.annotationsError = '';
      this.annotationsHint = '';
    }
  }

  private syncEvidenceFromAnnotations(): void {
    const merged: EvidenceOption[] = this.evidenceOptions.slice();
    const seen: Set<string> = new Set<string>();
    for (const e of merged) {
      seen.add(e.id);
    }
    for (const a of this.annotations) {
      if (a.evidence_id.length > 0 && !seen.has(a.evidence_id)) {
        seen.add(a.evidence_id);
        merged.push({ id: a.evidence_id, label: `案件证据 ${a.evidence_id}` });
      }
    }
    this.evidenceOptions = merged;
  }

  private async loadEvidenceOptions(): Promise<void> {
    const caseId: string = this.caseRef.trim();
    if (!this.agentConfigured || caseId.length === 0) {
      return;
    }
    if (this.evidenceLoading) {
      return;
    }
    this.evidenceLoading = true;
    try {
      const list: EvidenceOption[] = await agentAnnotationService.fetchEvidenceOptions(caseId);
      // 请求期间案件已切换：丢弃过期结果
      if (this.caseRef.trim() !== caseId) {
        return;
      }
      if (list.length > 0) {
        this.evidenceOptions = list;
        this.syncEvidenceFromAnnotations();
      }
    } catch (e) {
      // 证据列表为可选增强，失败不阻塞标注
    } finally {
      this.evidenceLoading = false;
    }
  }

  private async refreshAnnotations(silent: boolean = false): Promise<void> {
    const caseId: string = this.caseRef.trim();
    this.annotationsError = '';
    if (!this.agentConfigured) {
      this.annotationsHint = '未配置 Agent 标注服务，无法读取标注';
      return;
    }
    if (caseId.length === 0) {
      this.annotationsHint = '请先填写关联案件编号后可读取空间标注';
      return;
    }
    if (this.annotationsLoading) {
      return;
    }
    this.annotationsLoading = true;
    try {
      const list: SceneAnnotation[] = await agentAnnotationService.list(caseId);
      // 请求期间案件已切换：丢弃过期结果，避免把旧案件标注显示到新案件
      if (this.caseRef.trim() !== caseId) {
        return;
      }
      this.annotations = list;
      this.annotationsCaseId = caseId;
      this.annotationsHint = list.length > 0 ? `已读取 ${list.length} 条真实标注` : '该案件暂无空间标注';
      this.syncEvidenceFromAnnotations();
    } catch (e) {
      const msg: string = annotationErrorMessage(e);
      this.annotationsError = msg;
      if (!silent) {
        this.annotationsHint = '';
      }
    } finally {
      this.annotationsLoading = false;
    }
  }

  private async submitAnnotation(): Promise<void> {
    this.annoFormError = '';
    this.annoFormNotice = '';
    const caseId: string = this.caseRef.trim();
    if (!this.agentConfigured) {
      this.annoFormError = '未配置 Agent 标注服务，请先填写地址并保存';
      return;
    }
    if (caseId.length === 0) {
      this.annoFormError = '请先填写关联案件编号';
      return;
    }
    if (this.annoLabel.trim().length === 0) {
      this.annoFormError = '请填写标注标签';
      return;
    }
    if (this.annoSubmitting) {
      return;
    }
    this.annoSubmitting = true;
    try {
      const annoUid: string = `ann_${Date.now()}_${Math.floor(Math.random() * 100000)}`;
      const draft: SceneAnnotationDraft = {
        case_id: caseId,
        evidence_id: this.annoEvidenceId,
        kind: this.annoKind,
        label: this.annoLabel.trim(),
        x: clamp01(this.annoX),
        y: clamp01(this.annoY),
        z: clamp01(this.annoZ),
        note: this.annoNote.trim(),
        uid: annoUid,
        client_id: annoUid
      };
      await agentAnnotationService.create(draft);
      this.annoFormNotice = '标注已写入桌面 Agent';
      this.annoLabel = '';
      this.annoNote = '';
      promptAction.showToast({ message: '标注已添加' });
      await this.refreshAnnotations();
    } catch (e) {
      this.annoFormError = annotationErrorMessage(e);
    } finally {
      this.annoSubmitting = false;
    }
  }

  build() {
    Stack() {
      Scroll() {
        Column({ space: 14 }) {
          // 标题：仅端侧扫描
          Row() {
            Column({ space: 3 }) {
              Text('三维现场重建')
                .fontSize(24)
                .fontWeight(FontWeight.Bold)
                .fontColor(Theme.TEXT_PRIMARY)
              Text('端侧 3DGS 扫描（SpatialReconKit 本地重建，不联网）+ 现场空间标注')
                .fontSize(11)
                .fontColor(Theme.TEXT_SECONDARY)
            }
            .alignItems(HorizontalAlign.Start)
            .layoutWeight(1)
            Text('端侧')
              .fontSize(10)
              .fontWeight(FontWeight.Bold)
              .fontColor(Theme.ACCENT_PURPLE)
              .padding({ left: 9, right: 9, top: 5, bottom: 5 })
              .backgroundColor('rgba(124,92,255,0.12)')
              .borderRadius(10)
          }
          .width('100%')
          .margin({ top: 4 })

          Button('端侧 3DGS 扫描（本地重建，不联网）')
            .width('100%')
            .height(44)
            .type(ButtonType.Capsule)
            .fontSize(13)
            .fontColor('#FFFFFF')
            .backgroundColor(Theme.ACCENT_PURPLE)
            .onClick((): void => { this.showNativeScan = true; })
          Text('使用手机相机绕现场扫描，SpatialReconKit 在端侧生成 PLY，可旋转/缩放查看并点选标注')
            .fontSize(10)
            .fontColor(Theme.TEXT_SECONDARY)
            .width('100%')

          if (this.error.length > 0) {
            Text(this.error)
              .fontSize(11)
              .fontColor(Theme.ERROR)
              .width('100%')
              .padding(10)
              .backgroundColor('rgba(239,68,68,0.08)')
              .borderRadius(10)
          }

          // 现场空间标注（与桌面 Agent 同步）
          this.AnnotationPanel()

          Text('端侧 3DGS 扫描与重建全部在本机完成，不依赖任何在线重建服务。')
            .fontSize(10)
            .fontColor(Theme.TEXT_TERTIARY)
            .lineHeight(15)
            .width('100%')
            .margin({ top: 4, bottom: 20 })
        }
        .padding(14)
        .width('100%')
      }
      .width('100%')
      .height('100%')
      .scrollBar(BarState.Off)

      if (this.showNativeScan) {
        Column({ space: 8 }) {
          Row() {
            Text('端侧 3DGS 现场扫描').fontSize(16).fontWeight(FontWeight.Bold).fontColor(Theme.TEXT_PRIMARY)
            Blank()
            Text('关闭').fontSize(12).fontColor(Theme.TEXT_SECONDARY)
              .padding({ left: 12, right: 12, top: 6, bottom: 6 })
              .backgroundColor(Theme.GLASS_STRONG).borderRadius(10)
              .onClick((): void => { this.showNativeScan = false; })
          }.width('100%')
          Scan3DPage({ caseId: this.caseRef })
            .layoutWeight(1)
        }
        .width('96%')
        .height('92%')
        .padding(12)
        .backgroundColor('rgba(255,255,255,0.98)')
        .borderRadius(20)
        .shadow({ radius: 26, color: 'rgba(15,23,42,0.22)', offsetY: 10 })
        .zIndex(300)
      }
    }
    .width('100%')
    .height('100%')
    .backgroundColor(Theme.BG_DEEP)
  }

  @Builder
  KindSelector() {
    Column({ space: 6 }) {
      Row({ space: 7 }) {
        Row()
          .width(9)
          .height(9)
          .borderRadius(5)
          .backgroundColor(annotationKindColor(this.annoKind))
        Text(annotationKindLabel(this.annoKind))
          .fontSize(12)
          .fontColor(Theme.TEXT_PRIMARY)
        Blank()
        Text(this.annoKindMenu ? '收起' : '展开')
          .fontSize(10)
          .fontColor(Theme.QUANTUM_BLUE)
      }
      .width('100%')
      .padding({ left: 12, right: 12, top: 10, bottom: 10 })
      .backgroundColor(Theme.GLASS_STRONG)
      .borderRadius(12)
      .onClick((): void => { this.annoKindMenu = !this.annoKindMenu; })

      if (this.annoKindMenu) {
        Flex({ wrap: FlexWrap.Wrap }) {
          ForEach(SCENE_ANNOTATION_KINDS, (opt: SceneAnnotationKindOption) => {
            Row({ space: 5 }) {
              Row()
                .width(8)
                .height(8)
                .borderRadius(4)
                .backgroundColor(opt.color)
              Text(opt.label)
                .fontSize(11)
                .fontColor(this.annoKind === opt.value ? Theme.TEXT_PRIMARY : Theme.TEXT_SECONDARY)
            }
            .padding({ left: 10, right: 10, top: 7, bottom: 7 })
            .backgroundColor(this.annoKind === opt.value ? 'rgba(47,107,255,0.14)' : Theme.GLASS_STRONG)
            .borderRadius(10)
            .margin({ right: 6, bottom: 6 })
            .onClick((): void => {
              this.annoKind = opt.value;
              this.annoKindMenu = false;
            })
          }, (opt: SceneAnnotationKindOption) => opt.value)
        }
        .width('100%')
      }
    }
    .width('100%')
  }

  @Builder
  AnnotationRow(a: SceneAnnotation) {
    Row({ space: 8 }) {
      Row()
        .width(10)
        .height(10)
        .borderRadius(5)
        .backgroundColor(annotationKindColor(a.kind))
        .margin({ top: 3 })
      Column({ space: 2 }) {
        Row({ space: 6 }) {
          Text(a.label.length > 0 ? a.label : '(无标签)')
            .fontSize(11)
            .fontColor(Theme.TEXT_PRIMARY)
            .layoutWeight(1)
            .maxLines(1)
            .textOverflow({ overflow: TextOverflow.Ellipsis })
          Text(annotationKindLabel(a.kind))
            .fontSize(9)
            .fontColor(annotationKindColor(a.kind))
            .padding({ left: 6, right: 6, top: 2, bottom: 2 })
            .backgroundColor('rgba(15,23,42,0.05)')
            .borderRadius(6)
        }
        .width('100%')
        Text(`x ${a.x.toFixed(2)} · y ${a.y.toFixed(2)} · z ${a.z.toFixed(2)}`)
          .fontSize(9)
          .fontColor(Theme.TEXT_TERTIARY)
          .width('100%')
        if (a.evidence_id.length > 0) {
          Text(`关联证据：${a.evidence_id}`)
            .fontSize(9)
            .fontColor(Theme.TEXT_SECONDARY)
            .maxLines(1)
            .textOverflow({ overflow: TextOverflow.Ellipsis })
            .width('100%')
        }
        if (a.note.length > 0) {
          Text(a.note)
            .fontSize(9)
            .fontColor(Theme.TEXT_SECONDARY)
            .maxLines(2)
            .textOverflow({ overflow: TextOverflow.Ellipsis })
            .width('100%')
        }
      }
      .layoutWeight(1)
      .alignItems(HorizontalAlign.Start)
      if (formatAnnotationTime(a.created_at).length > 0) {
        Text(formatAnnotationTime(a.created_at))
          .fontSize(9)
          .fontColor(Theme.TEXT_TERTIARY)
      }
    }
    .width('100%')
    .padding(9)
    .backgroundColor(Theme.GLASS_STRONG)
    .borderRadius(11)
    .border({ width: 1, color: Theme.GLASS_BORDER })
    .alignItems(VerticalAlign.Top)
  }

  @Builder
  AnnotationPanel() {
    Column({ space: 10 }) {
      Row() {
        Column({ space: 2 }) {
          Text('现场空间标注')
            .fontSize(14)
            .fontWeight(FontWeight.Medium)
            .fontColor(Theme.TEXT_PRIMARY)
          Text('证据 / 足迹 / 工具 / 尸体 / 摄像头 / 痕迹，真实写入桌面 Agent')
            .fontSize(10)
            .fontColor(Theme.TEXT_TERTIARY)
        }
        .alignItems(HorizontalAlign.Start)
        .layoutWeight(1)
        Text(this.agentConfigured ? 'Agent 已配置' : '未配置')
          .fontSize(10)
          .fontColor(this.agentConfigured ? Theme.SUCCESS : Theme.WARNING)
      }
      .width('100%')

      Text(`标注服务：${this.agentBaseUrl.trim().length > 0 ? this.agentBaseUrl : '未配置'}`)
        .fontSize(12)
        .fontColor(this.agentBaseUrl.trim().length > 0 ? Theme.TEXT_PRIMARY : Theme.WARNING)
        .width('100%')
      Text('现场标注与案件、同步队列共用同一犀照地址与令牌，请在「设置 → 同步与令牌（犀照）」统一配置。')
        .fontSize(10)
        .fontColor(Theme.TEXT_TERTIARY)
        .width('100%')
        .lineHeight(15)
      Button('去设置统一配置')
        .height(38)
        .type(ButtonType.Capsule)
        .fontSize(12)
        .fontColor(Theme.QUANTUM_BLUE)
        .backgroundColor(Theme.GLASS_STRONG)
        .border({ width: 1, color: Theme.GLASS_BORDER })
        .onClick((): void => { this.openUnifiedSettings(); })
      Row({ space: 8 }) {
        TextInput({ placeholder: '关联案件编号 / ID（用于标注读写）', text: this.caseRef })
          .fontSize(12)
          .height(38)
          .borderRadius(12)
          .backgroundColor(Theme.GLASS_STRONG)
          .layoutWeight(1)
          .onChange((v: string): void => { this.onCaseRefChange(v); })
        Text(this.annotationsLoading ? '同步中…' : '同步标注')
          .fontSize(11)
          .fontColor(Theme.QUANTUM_BLUE)
          .padding({ left: 12, right: 12, top: 9, bottom: 9 })
          .backgroundColor('rgba(47,107,255,0.10)')
          .borderRadius(10)
          .onClick((): void => {
            this.refreshAnnotations();
            this.loadEvidenceOptions();
          })
      }
      .width('100%')

      if (!this.agentConfigured) {
        Text('未配置 Agent 标注服务：标注功能不可用，页面其余功能不受影响。')
          .fontSize(10)
          .fontColor(Theme.WARNING)
          .width('100%')
          .padding(9)
          .backgroundColor('rgba(245,158,11,0.10)')
          .borderRadius(10)
      }

      Row({ space: 8 }) {
        Text('关联证据（可选）')
          .fontSize(11)
          .fontColor(Theme.TEXT_SECONDARY)
        Text(this.annoEvidenceId.length > 0 ? `已选 ${this.annoEvidenceId}` : '未选择')
          .fontSize(9)
          .fontColor(Theme.TEXT_TERTIARY)
          .layoutWeight(1)
          .maxLines(1)
          .textOverflow({ overflow: TextOverflow.Ellipsis })
        Text(this.evidenceLoading ? '读取中…' : '读取证据列表')
          .fontSize(10)
          .fontColor(Theme.ACCENT_PURPLE)
          .onClick((): void => { this.loadEvidenceOptions(); })
      }
      .width('100%')

      if (this.evidenceOptions.length > 0) {
        Flex({ wrap: FlexWrap.Wrap }) {
          ForEach(this.evidenceOptions, (e: EvidenceOption) => {
            Text(e.label)
              .fontSize(10)
              .fontColor(this.annoEvidenceId === e.id ? '#FFFFFF' : Theme.TEXT_SECONDARY)
              .padding({ left: 9, right: 9, top: 5, bottom: 5 })
              .backgroundColor(this.annoEvidenceId === e.id ? Theme.ACCENT_PURPLE : Theme.GLASS_STRONG)
              .borderRadius(9)
              .margin({ right: 6, bottom: 6 })
              .maxLines(1)
              .constraintSize({ maxWidth: 180 })
              .textOverflow({ overflow: TextOverflow.Ellipsis })
              .onClick((): void => {
                this.annoEvidenceId = this.annoEvidenceId === e.id ? '' : e.id;
              })
          }, (e: EvidenceOption) => e.id)
        }
        .width('100%')
      } else {
        Text('服务端未返回证据列表时，可只填写案件编号与标签创建标注。')
          .fontSize(9)
          .fontColor(Theme.TEXT_TERTIARY)
          .width('100%')
      }

      this.KindSelector()

      TextInput({ placeholder: '标注标签，例如：带血刀具 / 脚印 #2', text: this.annoLabel })
        .fontSize(12)
        .height(38)
        .borderRadius(12)
        .backgroundColor(Theme.GLASS_STRONG)
        .width('100%')
        .onChange((v: string): void => { this.annoLabel = v; })
      TextInput({ placeholder: '备注（可选）', text: this.annoNote })
        .fontSize(12)
        .height(38)
        .borderRadius(12)
        .backgroundColor(Theme.GLASS_STRONG)
        .width('100%')
        .onChange((v: string): void => { this.annoNote = v; })

      Row({ space: 8 }) {
        Text('X')
          .fontSize(10)
          .fontColor(Theme.TEXT_SECONDARY)
          .width(14)
        Slider({ value: this.annoX, min: 0, max: 1, step: 0.01 })
          .layoutWeight(1)
          .selectedColor(Theme.ACCENT_PURPLE)
          .onChange((v: number): void => { this.annoX = v; })
        Text(this.annoX.toFixed(2))
          .fontSize(10)
          .fontColor(Theme.TEXT_TERTIARY)
          .width(30)
      }
      .width('100%')
      Row({ space: 8 }) {
        Text('Y')
          .fontSize(10)
          .fontColor(Theme.TEXT_SECONDARY)
          .width(14)
        Slider({ value: this.annoY, min: 0, max: 1, step: 0.01 })
          .layoutWeight(1)
          .selectedColor(Theme.ACCENT_PURPLE)
          .onChange((v: number): void => { this.annoY = v; })
        Text(this.annoY.toFixed(2))
          .fontSize(10)
          .fontColor(Theme.TEXT_TERTIARY)
          .width(30)
      }
      .width('100%')
      Row({ space: 8 }) {
        Text('Z')
          .fontSize(10)
          .fontColor(Theme.TEXT_SECONDARY)
          .width(14)
        Slider({ value: this.annoZ, min: 0, max: 1, step: 0.01 })
          .layoutWeight(1)
          .selectedColor(Theme.ACCENT_PURPLE)
          .onChange((v: number): void => { this.annoZ = v; })
        Text(this.annoZ.toFixed(2))
          .fontSize(10)
          .fontColor(Theme.TEXT_TERTIARY)
          .width(30)
      }
      .width('100%')
      Text('x/y 为归一化平面坐标，映射到预览宽高；z 仅作层级/透明度提示')
        .fontSize(9)
        .fontColor(Theme.TEXT_TERTIARY)
        .width('100%')

      Button(this.annoSubmitting ? '正在写入 Agent…' : '添加空间标注')
        .width('100%')
        .height(42)
        .type(ButtonType.Capsule)
        .fontSize(13)
        .fontColor('#FFFFFF')
        .backgroundColor(this.agentConfigured && this.caseRef.trim().length > 0
          ? Theme.ACCENT_PURPLE : Theme.TEXT_TERTIARY)
        .enabled(this.agentConfigured && this.caseRef.trim().length > 0 && !this.annoSubmitting)
        .onClick((): void => { this.submitAnnotation(); })

      if (this.annoFormError.length > 0) {
        Text(this.annoFormError)
          .fontSize(10)
          .fontColor(Theme.ERROR)
          .width('100%')
          .padding(9)
          .backgroundColor('rgba(239,68,68,0.08)')
          .borderRadius(10)
      }
      if (this.annoFormNotice.length > 0) {
        Text(this.annoFormNotice)
          .fontSize(10)
          .fontColor(Theme.SUCCESS)
          .width('100%')
      }

      Divider()
        .color(Theme.GLASS_BORDER)
      Row() {
        Text(this.annotationsCaseId.length > 0
          ? `案件 ${this.annotationsCaseId} 的标注（${this.annotations.length}）`
          : `已同步标注（${this.annotations.length}）`)
          .fontSize(11)
          .fontColor(Theme.TEXT_SECONDARY)
        Blank()
        if (this.agentNotice.length > 0) {
          Text(this.agentNotice)
            .fontSize(9)
            .fontColor(Theme.QUANTUM_BLUE)
            .margin({ right: 8 })
            .maxLines(1)
            .constraintSize({ maxWidth: 160 })
        }
        Text(this.annotationsLoading ? '刷新中…' : '刷新')
          .fontSize(10)
          .fontColor(Theme.QUANTUM_BLUE)
          .onClick((): void => { this.refreshAnnotations(); })
      }
      .width('100%')

      if (this.annotationsError.length > 0) {
        Text(this.annotationsError)
          .fontSize(10)
          .fontColor(Theme.ERROR)
          .width('100%')
          .padding(9)
          .backgroundColor('rgba(239,68,68,0.08)')
          .borderRadius(10)
      }
      if (this.annotationsHint.length > 0) {
        Text(this.annotationsHint)
          .fontSize(9)
          .fontColor(Theme.TEXT_TERTIARY)
          .width('100%')
      }
      if (this.annotations.length > 0) {
        Column({ space: 6 }) {
          ForEach(this.annotations.slice(0, 20), (a: SceneAnnotation, index: number) => {
            this.AnnotationRow(a)
          }, (a: SceneAnnotation, index: number) => `${a.id}-${index}`)
        }
        .width('100%')
      }
    }
    .padding(14)
    .width('100%')
    .backgroundColor(Theme.GLASS_CARD)
    .backgroundBlurStyle(BlurStyle.Thin)
    .borderRadius(18)
    .border({ width: 1, color: Theme.GLASS_HIGHLIGHT })
    .shadow({ radius: 18, color: Theme.SHADOW, offsetY: 6 })
  }
}
