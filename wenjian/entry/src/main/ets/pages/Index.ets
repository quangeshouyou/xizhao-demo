// 应用主入口：浅色毛玻璃导航（浮动胶囊 Tab）+ 背景光晕 + 首启引导。
import { preferences } from '@kit.ArkData';
import { common } from '@kit.AbilityKit';
import { promptAction } from '@kit.ArkUI';
import { Theme } from '../theme/Theme';
import { eventBus, Topics } from '../common/EventBus';
import { PermissionService } from '../common/PermissionService';
import { Compliance, PRIVACY_TEXT, TERMS_TEXT, PERMISSION_TEXT } from '../common/Compliance';
import { webview } from '@kit.ArkWeb';
import { util } from '@kit.ArkTS';
import { FileUtil } from '../common/FileUtil';
import { ExportService } from '../common/ExportService';
import { meetingContext } from '../agents/MeetingContext';
import { MeetingPage } from './MeetingPage';
import { MinutesPage } from './MinutesPage';
import { MindMapPage } from './MindMapPage';
import { KnowledgePage } from './KnowledgePage';
import { AccessibilityPage } from './AccessibilityPage';
import { FieldNotesPage } from './FieldNotesPage';
import { SignTalkPage } from './SignTalkPage';
import { SignDialoguePage } from './SignDialoguePage';
import { SyncStatusPage } from './SyncStatusPage';
import { ProactiveHomePage } from './ProactiveHomePage';
import { VoiceAutoPage } from './VoiceAutoPage';
import { SignalLocatePage } from './SignalLocatePage';
import { CaseQuickLookPage } from './CaseQuickLookPage';

import { SettingsPage } from './SettingsPage';
import { AgentPage } from '../agent/AgentPage';
import { SiteWorkspace } from '../components/SiteWorkspace';
import { PushHintBar } from '../components/PushHintBar';
import { agentRepo } from '../agent/AgentRepository';
import { apiConfigSync } from '../agent/ApiConfigSync';
import { commandPermissions } from '../command/CommandPermissions';
import { ensureBuiltinCommands } from '../command/CommandActions';
import { intentClient, intentPageState } from '../command/IntentClient';
import { presenceReporter } from '../common/PresenceReporter';
import { stepReporter } from '../common/StepReporter';
import {
  NAV_TAB_AGENT,
  NAV_TAB_KNOWLEDGE,
  NAV_TAB_MEETING,
  NAV_TAB_MINDMAP,
  NAV_TAB_MINUTES,
  NAV_TAB_SETTINGS,
  NAV_TAB_SITE,
  tabToIntentPage,
  tabToPresenceActivity,
  tabToPresencePage
} from '../common/PresenceLogic';

// 底部 5 项：会议(0) / 纪要(1) / 现场(4) / 设置(6) / 更多(面板)
// 现场页内通过顶部「三维重建 | 现场采集」分段承载原现场页与原扫描页；不再有独立「扫描」Tab。
const TABS: string[] = ['会议', '纪要', '思维图', '知识库', '现场', '闻简', '设置'];
const PRIMARY_TABS: number[] = [0, 1, 4, 6];
// 「更多」面板内的次级入口：思维图(2)、知识库(3)、闻简(5)
const MORE_TABS: number[] = [2, 3, 5];
const SITE_RECON: string = 'recon';
const SITE_CAPTURE: string = 'capture';

@Entry
@Component
struct Index {
  @State private current: number = 0;
  @State private showPrivacy: boolean = false;
  @State private legalType: number = 0;
  @State private legalOnly: boolean = false;
  private pdfController: webview.WebviewController = new webview.WebviewController();
  private pdfPending: boolean = false;
  private pdfFileName: string = '';
  private pdfGen: number = 0;
  @State private pdfVisible: boolean = false;
  private pdfSrc: string = '';
  @State private showGuide: boolean = false;
  @State private showMore: boolean = false;
  @State private showAccessibility: boolean = false;
  @State private showFieldNotes: boolean = false;
  @State private showSignTalk: boolean = false;
  @State private showSignDialogue: boolean = false;
  @State private showSyncStatus: boolean = false;
  @State private showProactiveHome: boolean = false;
  @State private showVoiceAuto: boolean = false;
  @State private showSignalLocate: boolean = false;
  @State private showCaseQuick: boolean = false;
  @State private siteSegment: string = 'recon';
  private controller: TabsController = new TabsController();

  /**
   * 系统返回键：
   * 1) 隐私/协议弹窗打开时仅关闭弹窗；
   * 2) 「更多」面板打开时收起面板；
   * 3) 现场页处于「现场采集」子分段时回到默认根「三维重建」；
   * 4) 其余情况返回 false，交给系统退出/切后台。
   */
  onBackPress(): boolean {
    if (this.showSignalLocate) {
      this.showSignalLocate = false;
      return true;
    }
    if (this.showCaseQuick) {
      this.showCaseQuick = false;
      return true;
    }
    if (this.showVoiceAuto) {
      this.showVoiceAuto = false;
      return true;
    }
    if (this.showProactiveHome) {
      this.showProactiveHome = false;
      return true;
    }
    if (this.showSyncStatus) {
      this.showSyncStatus = false;
      return true;
    }
    if (this.showSignDialogue) {
      this.showSignDialogue = false;
      return true;
    }
    if (this.showSignTalk) {
      this.showSignTalk = false;
      return true;
    }
    if (this.showFieldNotes) {
      this.showFieldNotes = false;
      return true;
    }
    if (this.showAccessibility) {
      this.showAccessibility = false;
      return true;
    }
    if (this.showPrivacy) {
      this.showPrivacy = false;
      this.legalOnly = false;
      return true;
    }
    if (this.showMore) {
      this.showMore = false;
      return true;
    }
    if (this.current === NAV_TAB_SITE && this.siteSegment !== SITE_RECON) {
      this.jumpTab(NAV_TAB_SITE, SITE_RECON);
      return true;
    }
    return false;
  }

  private commandSub: (p: Record<string, Object>) => void = (p): void => {
    const action: string = (p['action'] as string) ?? '';
    if (action === 'goto_scan') {
      this.jumpTab(NAV_TAB_SITE, SITE_CAPTURE);
    } else if (action === 'goto_scene' || action === 'goto_recon') {
      this.jumpTab(NAV_TAB_SITE, SITE_RECON);
    } else if (action === 'goto_meeting' || action === 'start') {
      this.jumpTab(NAV_TAB_MEETING);
    } else if (action === 'goto_minutes' || action === 'stop') {
      this.jumpTab(NAV_TAB_MINUTES);
    } else if (action === 'goto_settings') {
      this.jumpTab(NAV_TAB_SETTINGS);
    } else if (action === 'goto_mindmap') {
      this.jumpTab(NAV_TAB_MINDMAP);
    } else if (action === 'goto_knowledge') {
      this.jumpTab(NAV_TAB_KNOWLEDGE);
    } else if (action === 'goto_agent') {
      this.jumpTab(NAV_TAB_AGENT);
    } else if (action === 'open_more') {
      this.showMore = true;
    }
  };

  /** 统一指令总线导航：NAV_TAB（tab 序号 + 可选 segment，或 TABS 名称） */
  private navTabSub: (p: Record<string, Object>) => void = (p): void => {
    const tab: number = (p['tab'] as number) ?? -1;
    const rawSeg: string = (p['segment'] as string) ?? '';
    const seg: string = rawSeg === SITE_CAPTURE ? SITE_CAPTURE : (rawSeg === SITE_RECON ? SITE_RECON : '');
    if (tab >= 0 && tab < TABS.length) {
      this.jumpTab(tab, seg);
      return;
    }
    const name: string = (p['name'] as string) ?? '';
    if (name.length > 0) {
      if (name === '扫描' || name === '现场采集') {
        this.jumpTab(NAV_TAB_SITE, SITE_CAPTURE);
        return;
      }
      if (name === '现场' || name === '三维重建') {
        this.jumpTab(NAV_TAB_SITE, SITE_RECON);
        return;
      }
      const idx: number = TABS.indexOf(name);
      if (idx >= 0) {
        this.jumpTab(idx);
      }
    }
  };

  /** 现场页分段事件（外部也可通过 SITE_SEGMENT 切换并导航到现场页） */
  private siteSegSub: (p: Record<string, Object>) => void = (p): void => {
    if (p['source'] === 'index') {
      return;
    }
    const seg: string = (p['segment'] as string) === SITE_CAPTURE ? SITE_CAPTURE : SITE_RECON;
    this.jumpTab(NAV_TAB_SITE, seg);
  };

  /** 站点分段选择（SiteWorkspace 回调）：更新状态/持久化/页面语义/态势并广播 */
  private onSiteSegmentPick(seg: string): void {
    const next: string = seg === SITE_CAPTURE ? SITE_CAPTURE : SITE_RECON;
    this.siteSegment = next;
    if (this.current === NAV_TAB_SITE) {
      intentPageState.setPage(tabToIntentPage(NAV_TAB_SITE, next));
      this.reportPresence();
    }
    void this.saveSiteSegment(next);
    eventBus.emit(Topics.SITE_SEGMENT, { segment: next, source: 'index' });
    const ds: Record<string, Object> = {};
    ds['segment'] = next;
    stepReporter.step('page', 'site_segment', meetingContext.caseId, meetingContext.caseTitle, 'ok', ds);
  }

  private async saveSiteSegment(seg: string): Promise<void> {
    try {
      const ctx: common.UIAbilityContext = getContext(this) as common.UIAbilityContext;
      const store: preferences.Preferences = await preferences.getPreferences(ctx, 'yixiang_ui');
      await store.put('site_segment', seg);
      await store.flush();
    } catch (e) {
      // 持久化失败不影响当前分段
    }
  }

  private updatePageState(index: number): void {
    if (index >= 0 && index < TABS.length) {
      intentPageState.setPage(tabToIntentPage(index, this.siteSegment));
    }
  }

  private reportPresence(): void {
    if (this.current < 0 || this.current >= TABS.length) {
      return;
    }
    presenceReporter.setPage(tabToPresencePage(this.current, this.siteSegment));
    presenceReporter.setActivity(tabToPresenceActivity(this.current, this.siteSegment));
  }

  private jumpTab(index: number, segment?: string): void {
    if (index < 0 || index >= TABS.length) {
      return;
    }
    this.current = index;
    if (index === NAV_TAB_SITE && segment !== undefined && segment.length > 0) {
      const seg: string = segment === SITE_CAPTURE ? SITE_CAPTURE : SITE_RECON;
      if (seg !== this.siteSegment) {
        this.siteSegment = seg;
        void this.saveSiteSegment(seg);
        eventBus.emit(Topics.SITE_SEGMENT, { segment: seg, source: 'index' });
      }
    }
    this.updatePageState(index);
    this.reportPresence();
    const dt: Record<string, Object> = {};
    dt['tab'] = index >= 0 && index < TABS.length ? TABS[index] : `${index}`;
    dt['segment'] = index === NAV_TAB_SITE ? this.siteSegment : '';
    stepReporter.step('page', 'tab_switched', meetingContext.caseId, meetingContext.caseTitle, 'ok', dt);
    try {
      this.controller.changeIndex(index);
    } catch (e) {
      console.error(`[Index] jumpTab: ${JSON.stringify(e)}`);
    }
  }

  private pdfSub: (p: Record<string, Object>) => void = (p): void => {
    const html: string = (p['html'] as string) ?? '';
    if (html.length === 0) {
      return;
    }
    this.pdfFileName = (p['fileName'] as string) ?? '';
    this.pdfPending = true;
    // 代际号：旧请求的超时定时器不得误伤后续新请求
    this.pdfGen += 1;
    const gen: number = this.pdfGen;
    // 内容直接作为 data: URL（base64），随 Web 挂载一起加载；
    // base64 只膨胀 1.33 倍，远小于 encodeURIComponent，适合内嵌图片的报告。
    const enc: Uint8Array = new util.TextEncoder().encodeInto(html);
    this.pdfSrc = 'data:text/html;base64,' + new util.Base64Helper().encodeToStringSync(enc);
    this.pdfController = new webview.WebviewController();
    this.pdfVisible = true;
    console.info(`[PDF] html=${html.length} src=${this.pdfSrc.length}`);
    // 超时按内容大小放宽：长报告含多张内嵌图片时 Web 渲染需要更久
    const timeoutMs: number = Math.max(10000, Math.min(90000, 10000 + Math.round(html.length / 40)));
    setTimeout((): void => {
      if (this.pdfPending && this.pdfGen === gen) {
        this.pdfPending = false;
        this.pdfVisible = false;
        console.error(`[PDF] timeout waiting onPageEnd after ${timeoutMs}ms`);
        promptAction.showToast({ message: 'PDF 生成超时：内容较大渲染未完成，请重试或导出 Word/PPT' });
      }
    }, timeoutMs);
  };

  private pdfErr(e: Object): string {
    if (e instanceof Error) {
      const m: string = (e as Error).message;
      return m === 'EXPORT_CANCELLED' ? '已取消保存' : (m.length > 0 ? m : '未知错误');
    }
    try {
      const s: string = JSON.stringify(e);
      return s.length > 0 ? s : `${e}`;
    } catch (err) {
      return `${e}`;
    }
  }

  private async savePdf(): Promise<void> {
    if (!this.pdfPending) {
      return;
    }
    this.pdfPending = false;
    try {
      // 等完成首次绘制再截，否则 createPdf 会拿到空白页
      await new Promise<void>((resolve: () => void): void => {
        setTimeout(resolve, 500);
      });
      const data: webview.PdfData = await this.pdfController.createPdf({
        width: 8.27, height: 11.69, marginTop: 0.5, marginBottom: 0.5,
        marginLeft: 0.5, marginRight: 0.5, scale: 1, shouldPrintBackground: true
      });
      const bytes: Uint8Array = data.pdfArrayBuffer();
      this.pdfVisible = false; // 已截取完成，立即隐藏生成用页面
      console.info(`[PDF] bytes=${bytes.length}`);
      if (bytes.length === 0) {
        console.error('[PDF] createPdf returned empty');
        promptAction.showToast({ message: 'PDF 生成失败：内容为空' });
        return;
      }
      // 与 Word/PPT 一致：交给系统文件选择器保存到公共目录，返回他人可读的 URI，
      // 否则写到应用沙箱后系统查看器无权读取，表现为“打不开”。
      const ctx: common.UIAbilityContext = getContext(this) as common.UIAbilityContext;
      const fileName: string = this.pdfFileName.length > 0 ? this.pdfFileName : `会议总结_${Date.now()}.pdf`;
      const uri: string = await ExportService.saveBytes(ctx, fileName, bytes);
      meetingContext.exportFiles = [...meetingContext.exportFiles, uri];
      eventBus.emit(Topics.SUMMARY_EXPORT_READY, { count: meetingContext.exportFiles.length });
      promptAction.showToast({ message: `PDF 已导出：${uri}` });
      const dp: Record<string, Object> = {};
      dp['format'] = 'pdf';
      stepReporter.step('minutes', 'exported', meetingContext.caseId, meetingContext.caseTitle, 'ok', dp);
    } catch (e) {
      this.pdfVisible = false;
      console.error(`[PDF] ${JSON.stringify(e)}`);
      promptAction.showToast({ message: `PDF 导出失败：${this.pdfErr(e)}` });
      const dp: Record<string, Object> = {};
      dp['format'] = 'pdf';
      stepReporter.step('minutes', 'exported', meetingContext.caseId, meetingContext.caseTitle, 'failed', dp);
    }
  }

  private legalSub: (p: Record<string, Object>) => void = (p): void => {
    this.legalType = (p['type'] as number) ?? 0;
    this.legalOnly = true;
    this.showPrivacy = true;
  };

  private navSub: (p: Record<string, Object>) => void = (): void => {
    this.jumpTab(NAV_TAB_MINUTES);
  };

  aboutToAppear(): void {
    ensureBuiltinCommands();
    this.updatePageState(NAV_TAB_MEETING);
    this.loadGuide();
    eventBus.on(Topics.NAV_MINUTES, this.navSub);
    eventBus.on(Topics.SHOW_LEGAL, this.legalSub);
    eventBus.on(Topics.PDF_REQUEST, this.pdfSub);
    eventBus.on(Topics.UI_COMMAND, this.commandSub);
    eventBus.on(Topics.NAV_TAB, this.navTabSub);
    eventBus.on(Topics.SITE_SEGMENT, this.siteSegSub);
    const ctx: common.UIAbilityContext = getContext(this) as common.UIAbilityContext;
    presenceReporter.ensureInit(ctx).then((): void => {
      presenceReporter.start();
      this.reportPresence();
    }).catch((e: Object): void => {
      console.error(`[Index] presence init: ${JSON.stringify(e)}`);
    });
    commandPermissions.ensure(ctx).catch((e: Object): void => {
      console.error(`[Index] perm ensure: ${JSON.stringify(e)}`);
    });
    // 连上犀照后自动同步其 DeepSeek / 豆包 API 配置（手机直连官方服务）
    const syncApi = async (): Promise<void> => {
      try {
        await agentRepo.ensureInit(ctx);
        // 首次启动缓存桌面语义能力目录（仅用于说明/UI，失败不影响主流程）
        intentClient.fetchCapabilities(false).catch((e: Object): void => {
          console.warn(`[Index] capabilities: ${JSON.stringify(e)}`);
        });
        await apiConfigSync.syncFromXizhao();
      } catch (e) {
        console.error(`[Index] api sync: ${JSON.stringify(e)}`);
      }
    };
    syncApi();
    Compliance.agreed(ctx).then((ok: boolean): void => {
      if (ok) {
        PermissionService.micAndCamera(ctx);
      } else {
        this.showPrivacy = true;
      }
    });
  }

  aboutToDisappear(): void {
    eventBus.off(Topics.NAV_MINUTES, this.navSub);
    eventBus.off(Topics.SHOW_LEGAL, this.legalSub);
    eventBus.off(Topics.PDF_REQUEST, this.pdfSub);
    eventBus.off(Topics.UI_COMMAND, this.commandSub);
    eventBus.off(Topics.NAV_TAB, this.navTabSub);
    eventBus.off(Topics.SITE_SEGMENT, this.siteSegSub);
  }

  private async loadGuide(): Promise<void> {
    try {
      const ctx: common.UIAbilityContext = getContext(this) as common.UIAbilityContext;
      const store: preferences.Preferences = await preferences.getPreferences(ctx, 'yixiang_ui');
      const seen: boolean = await store.get('guide_seen', false) as boolean;
      this.showGuide = !seen;
      const seg: string = await store.get('site_segment', 'recon') as string;
      if (seg === SITE_CAPTURE || seg === SITE_RECON) {
        this.siteSegment = seg;
      }
    } catch (e) {
      this.showGuide = false;
    }
  }

  private async dismissGuide(): Promise<void> {
    this.showGuide = false;
    try {
      const ctx: common.UIAbilityContext = getContext(this) as common.UIAbilityContext;
      const store: preferences.Preferences = await preferences.getPreferences(ctx, 'yixiang_ui');
      await store.put('guide_seen', true);
      await store.flush();
    } catch (e) {
      console.error(`[Index] guide persist: ${JSON.stringify(e)}`);
    }
  }

  private tabIcon(index: number): Resource {
    const icons: Resource[] = [
      $r('app.media.ic_tab_meeting'),
      $r('app.media.ic_tab_minutes'),
      $r('app.media.ic_tab_mind'),
      $r('app.media.ic_tab_know'),
      $r('app.media.ic_scan'),
      $r('app.media.ic_tab_agent'),
      $r('app.media.ic_tab_setting')
    ];
    return icons[index];
  }

  private isMoreActive(): boolean {
    return MORE_TABS.indexOf(this.current) >= 0;
  }

  private async agreePrivacy(): Promise<void> {
    if (this.legalOnly) {
      this.showPrivacy = false;
      this.legalOnly = false;
      return;
    }
    const ctx: common.UIAbilityContext = getContext(this) as common.UIAbilityContext;
    await Compliance.agree(ctx);
    this.showPrivacy = false;
    await PermissionService.micAndCamera(ctx);
    stepReporter.step('page', 'privacy_agreed', meetingContext.caseId, meetingContext.caseTitle, 'ok');
  }

  private declinePrivacy(): void {
    const ctx: common.UIAbilityContext = getContext(this) as common.UIAbilityContext;
    ctx.terminateSelf();
  }

  build() {
    Stack({ alignContent: Alignment.Bottom }) {
      Column()
        .width('100%')
        .height('100%')
        .linearGradient({
          angle: 155,
          colors: [[Theme.BG_DEEP, 0.0], [Theme.BG_GRADIENT, 1.0]]
        })

      this.Blob('#CFE0FF', 440, -150, -190)
      this.Blob('#E9D5FF', 360, 210, -130)
      this.Blob('#CFFAFE', 400, -90, 500)

      Column() {
        Tabs({ barPosition: BarPosition.End, controller: this.controller }) {
          TabContent() { MeetingPage() }
          TabContent() { MinutesPage() }
          TabContent() { MindMapPage() }
          TabContent() { KnowledgePage() }
          TabContent() {
            SiteWorkspace({
              segment: this.siteSegment,
              onSegmentChange: (seg: string): void => { this.onSiteSegmentPick(seg); }
            })
          }
          TabContent() { AgentPage() }
          TabContent() { SettingsPage() }
        }
        .barHeight(0)
        .animationDuration(320)
        .onChange((index: number): void => {
          this.current = index;
          this.updatePageState(index);
          this.reportPresence();
          const dt: Record<string, Object> = {};
          dt['tab'] = index >= 0 && index < TABS.length ? TABS[index] : `${index}`;
          stepReporter.step('page', 'tab_changed', meetingContext.caseId, meetingContext.caseTitle, 'ok', dt);
        })
        .width('100%')
        .layoutWeight(1)

        Row({ space: 2 }) {
          ForEach(PRIMARY_TABS, (index: number) => {
            this.NavButton(index)
          }, (index: number) => index.toString())
          this.MoreButton()
        }
        .width('96%')
        .height(62)
        .padding({ left: 6, right: 6 })
        .borderRadius(31)
        .backgroundColor('rgba(255,255,255,0.66)')
        .backgroundBlurStyle(BlurStyle.Thin)
        .border({ width: 1, color: 'rgba(255,255,255,0.9)' })
        .shadow({ radius: 30, color: 'rgba(15,23,42,0.14)', offsetY: 12 })
        .clip(true)
        .margin({ top: 6, bottom: 12 })
      }
      .width('100%')
      .height('100%')

      PushHintBar()

      if (this.showMore) {
        // 遮罩：点击空白处收起「更多」面板
        Column()
          .width('100%')
          .height('100%')
          .backgroundColor('rgba(15,23,42,0.16)')
          .onClick((): void => { this.showMore = false; })
          .zIndex(40)

        Column({ space: 2 }) {
          ForEach(MORE_TABS, (index: number) => {
            Row({ space: 10 }) {
              Image(this.tabIcon(index))
                .width(18)
                .height(18)
                .fillColor(this.current === index ? Theme.QUANTUM_BLUE : Theme.TEXT_TERTIARY)
              Text(TABS[index])
                .fontSize(13)
                .fontWeight(this.current === index ? FontWeight.Medium : FontWeight.Normal)
                .fontColor(this.current === index ? Theme.QUANTUM_BLUE : Theme.TEXT_PRIMARY)
              Blank()
              if (this.current === index) {
                Circle({ width: 6, height: 6 })
                  .fill(Theme.QUANTUM_BLUE)
              }
            }
            .width('100%')
            .height(46)
            .padding({ left: 14, right: 14 })
            .borderRadius(14)
            .backgroundColor(this.current === index ? 'rgba(47,107,255,0.10)' : Color.Transparent)
            .animation({ duration: 240, curve: Curve.EaseOut })
            .onClick((): void => {
              this.jumpTab(index);
              this.showMore = false;
            })
          }, (index: number) => index.toString())
          // 无障碍沟通入口：面向聋哑人/听障人士的辅助沟通页（文字播报 / 语音大字幕 / 手语短语）
          Row({ space: 10 }) {
            Circle({ width: 6, height: 6 })
              .fill(Theme.ENERGY_CYAN)
            Text('无障碍沟通')
              .fontSize(13)
              .fontWeight(FontWeight.Medium)
              .fontColor(Theme.TEXT_PRIMARY)
            Blank()
            Text('辅助')
              .fontSize(9)
              .fontColor(Theme.TEXT_TERTIARY)
          }
          .width('100%')
          .height(46)
          .padding({ left: 14, right: 14 })
          .borderRadius(14)
          .backgroundColor(Color.Transparent)
          .onClick((): void => {
            this.showMore = false;
            this.showAccessibility = true;
          })
          // 现场快速笔录入口：拍照/语音转写/位置/本地草稿/上传犀照
          Row({ space: 10 }) {
            Circle({ width: 6, height: 6 })
              .fill(Theme.ACCENT_PURPLE)
            Text('现场快速笔录')
              .fontSize(13)
              .fontWeight(FontWeight.Medium)
              .fontColor(Theme.TEXT_PRIMARY)
            Blank()
            Text('采集')
              .fontSize(9)
              .fontColor(Theme.TEXT_TERTIARY)
          }
          .width('100%')
          .height(46)
          .padding({ left: 14, right: 14 })
          .borderRadius(14)
          .backgroundColor(Color.Transparent)
          .onClick((): void => {
            this.showMore = false;
            this.showFieldNotes = true;
          })
          // 案件速查入口：犀照案件列表/详情摘要/搜索/离线缓存
          Row({ space: 10 }) {
            Circle({ width: 6, height: 6 })
              .fill(Theme.SUCCESS)
            Text('案件速查')
              .fontSize(13)
              .fontWeight(FontWeight.Medium)
              .fontColor(Theme.TEXT_PRIMARY)
            Blank()
            Text('缓存')
              .fontSize(9)
              .fontColor(Theme.TEXT_TERTIARY)
          }
          .width('100%')
          .height(46)
          .padding({ left: 14, right: 14 })
          .borderRadius(14)
          .backgroundColor(Color.Transparent)
          .onClick((): void => {
            this.showMore = false;
            this.showCaseQuick = true;
          })
          // 手语交流入口：3D 数字人手语演示（文字/语音→手语动作+拼音字母指语）+ 手语识别→文字
          Row({ space: 10 }) {
            Circle({ width: 6, height: 6 })
              .fill(Theme.QUANTUM_BLUE)
            Text('手语交流')
              .fontSize(13)
              .fontWeight(FontWeight.Medium)
              .fontColor(Theme.TEXT_PRIMARY)
            Blank()
            Text('3D手语')
              .fontSize(9)
              .fontColor(Theme.TEXT_TERTIARY)
          }
          .width('100%')
          .height(46)
          .padding({ left: 14, right: 14 })
          .borderRadius(14)
          .backgroundColor(Color.Transparent)
          .onClick((): void => {
            this.showMore = false;
            this.showSignTalk = true;
          })
          // 无障碍双向对话入口：手语识别/语音/文字 → 大模型 → 3D 手语 + 全双工语音
          Row({ space: 10 }) {
            Circle({ width: 6, height: 6 })
              .fill(Theme.ACCENT_PURPLE)
            Text('无障碍对话')
              .fontSize(13)
              .fontWeight(FontWeight.Medium)
              .fontColor(Theme.TEXT_PRIMARY)
            Blank()
            Text('双向')
              .fontSize(9)
              .fontColor(Theme.TEXT_TERTIARY)
          }
          .width('100%')
          .height(46)
          .padding({ left: 14, right: 14 })
          .borderRadius(14)
          .backgroundColor(Color.Transparent)
          .onClick((): void => {
            this.showMore = false;
            this.showSignDialogue = true;
          })
          // 同步与冲突中心入口：查看同步健康/冲突列表并人工解决
          Row({ space: 10 }) {
            Circle({ width: 6, height: 6 })
              .fill(Theme.SUCCESS)
            Text('同步与冲突')
              .fontSize(13)
              .fontWeight(FontWeight.Medium)
              .fontColor(Theme.TEXT_PRIMARY)
            Blank()
            Text('合并')
              .fontSize(9)
              .fontColor(Theme.TEXT_TERTIARY)
          }
          .width('100%')
          .height(46)
          .padding({ left: 14, right: 14 })
          .borderRadius(14)
          .backgroundColor(Color.Transparent)
          .onClick((): void => {
            this.showMore = false;
            this.showSyncStatus = true;
          })
          // 主动助手入口：期限/待办/冲突/证据/文书等主动提醒与已读确认
          Row({ space: 10 }) {
            Circle({ width: 6, height: 6 })
              .fill(Theme.ACCENT_PURPLE)
            Text('主动助手')
              .fontSize(13)
              .fontWeight(FontWeight.Medium)
              .fontColor(Theme.TEXT_PRIMARY)
            Blank()
            Text('提醒')
              .fontSize(9)
              .fontColor(Theme.TEXT_TERTIARY)
          }
          .width('100%')
          .height(46)
          .padding({ left: 14, right: 14 })
          .borderRadius(14)
          .backgroundColor(Color.Transparent)
          .onClick((): void => {
            this.showMore = false;
            this.showProactiveHome = true;
          })
          // 语音助手入口：全双工语音 → Auto-Pilot 多步编排 → 语音播报（无 TTS）
          Row({ space: 10 }) {
            Circle({ width: 6, height: 6 })
              .fill(Theme.QUANTUM_BLUE)
            Text('语音助手')
              .fontSize(13)
              .fontWeight(FontWeight.Medium)
              .fontColor(Theme.TEXT_PRIMARY)
            Blank()
            Text('编排')
              .fontSize(9)
              .fontColor(Theme.TEXT_TERTIARY)
          }
          .width('100%')
          .height(46)
          .padding({ left: 14, right: 14 })
          .borderRadius(14)
          .backgroundColor(Color.Transparent)
          .onClick((): void => {
            this.showMore = false;
            this.showVoiceAuto = true;
          })
          // 应急信号定位入口：星闪/蓝牙/Wi-Fi 扫描 + 两台闻简交叉定位 + 求救信标（无 TTS）
          Row({ space: 10 }) {
            Circle({ width: 6, height: 6 })
              .fill(Theme.SUCCESS)
            Text('应急信号定位')
              .fontSize(13)
              .fontWeight(FontWeight.Medium)
              .fontColor(Theme.TEXT_PRIMARY)
            Blank()
            Text('星闪/蓝牙')
              .fontSize(9)
              .fontColor(Theme.TEXT_TERTIARY)
          }
          .width('100%')
          .height(46)
          .padding({ left: 14, right: 14 })
          .borderRadius(14)
          .backgroundColor(Color.Transparent)
          .onClick((): void => {
            this.showMore = false;
            this.showSignalLocate = true;
          })
        }
        .width(180)
        .padding(8)
        .backgroundColor('rgba(255,255,255,0.94)')
        .backgroundBlurStyle(BlurStyle.Thin)
        .border({ width: 1, color: 'rgba(255,255,255,0.9)' })
        .borderRadius(18)
        .shadow({ radius: 26, color: 'rgba(15,23,42,0.18)', offsetY: 10 })
        .margin({ bottom: 92 })
        .zIndex(41)
      }

      // 无障碍沟通全屏浮层：文字→语音播报、语音转文字大字幕、手语/唇语短语上屏
      if (this.showAccessibility) {
        Column() {
          AccessibilityPage({
            onClose: (): void => {
              this.showAccessibility = false;
            }
          })
        }
        .width('100%')
        .height('100%')
        .zIndex(900)
      }

      // 现场快速笔录全屏浮层：拍照/语音转写/位置/本地草稿/提交犀照
      if (this.showFieldNotes) {
        Column() {
          FieldNotesPage({
            onClose: (): void => {
              this.showFieldNotes = false;
            }
          })
        }
        .width('100%')
        .height('100%')
        .zIndex(901)
      }

      // 手语交流全屏浮层：3D 数字人手语演示、手语识别→文字（词典驱动 + 模板绑定 + 全双工语音）
      if (this.showSignTalk) {
        Column() {
          SignTalkPage({
            onClose: (): void => {
              this.showSignTalk = false;
            }
          })
        }
        .width('100%')
        .height('100%')
        .zIndex(902)
      }

      // 无障碍双向对话全屏浮层：手语识别/语音/文字 → 大模型 → 3D 数字人整句手语 + 全双工语音
      if (this.showSignDialogue) {
        Column() {
          SignDialoguePage({
            onClose: (): void => {
              this.showSignDialogue = false;
            }
          })
        }
        .width('100%')
        .height('100%')
        .zIndex(903)
      }

      // 同步与冲突中心全屏浮层：健康状态 / 冲突列表 / 人工解决（local/remote/merged/ignore）
      if (this.showSyncStatus) {
        Column() {
          SyncStatusPage({
            onClose: (): void => {
              this.showSyncStatus = false;
            }
          })
        }
        .width('100%')
        .height('100%')
        .zIndex(904)
      }

      // 主动助手全屏浮层：真实扫描的期限/待办/冲突/证据/文书等提醒与已读确认
      if (this.showProactiveHome) {
        Column() {
          ProactiveHomePage({
            onClose: (): void => {
              this.showProactiveHome = false;
            }
          })
        }
        .width('100%')
        .height('100%')
        .zIndex(905)
      }

      // 语音助手全屏浮层：全双工语音/文字 → /autopilot/plan + run → 报告语音播报
      if (this.showVoiceAuto) {
        Column() {
          VoiceAutoPage({
            onClose: (): void => {
              this.showVoiceAuto = false;
            }
          })
        }
        .width('100%')
        .height('100%')
        .zIndex(906)
      }
      // 应急信号定位全屏浮层：Wi-Fi/蓝牙/星闪扫描 + GNSS + 两台闻简交叉定位 + 求救信标
      if (this.showSignalLocate) {
        Column() {
          SignalLocatePage({
            onClose: (): void => {
              this.showSignalLocate = false;
            }
          })
        }
        .width('100%')
        .height('100%')
        .zIndex(907)
      }

      // 案件速查全屏浮层：犀照案件列表/详情摘要/搜索/离线缓存
      if (this.showCaseQuick) {
        Column() {
          CaseQuickLookPage({
            onClose: (): void => {
              this.showCaseQuick = false;
            }
          })
        }
        .width('100%')
        .height('100%')
        .zIndex(903)
      }

      // 生成 PDF：按需挂载一个带内容的 Web（内容作为 data: URL 的 src），
      // 保证它是可见、已渲染的页面再截取，避免 loadData 隐藏态不生效导致 808B 空页。
      if (this.pdfVisible) {
        Web({ src: this.pdfSrc, controller: this.pdfController })
          .width('100%').height('100%')
          .zIndex(1000)
          .hitTestBehavior(HitTestMode.None)
          .onPageEnd((): void => { this.savePdf(); })
      }

      if (this.showPrivacy) {
        Column() {
          Column({ space: 10 }) {
            Text('隐私政策与用户协议')
              .fontSize(20)
              .fontWeight(FontWeight.Bold)
              .fontColor(Theme.TEXT_PRIMARY)
            Text(this.legalType === 0 ? '《隐私政策》' : (this.legalType === 1 ? '《用户协议》' : '《权限说明》'))
              .fontSize(10)
              .fontColor(Theme.TEXT_TERTIARY)
              .width('100%')
            Scroll() {
              Text(this.legalType === 0 ? PRIVACY_TEXT : (this.legalType === 1 ? TERMS_TEXT : PERMISSION_TEXT))
                .fontSize(11)
                .fontColor(Theme.TEXT_SECONDARY)
                .lineHeight(18)
                .width('100%')
            }
            .layoutWeight(1)
            .width('100%')
            .scrollBar(BarState.Off)

            Row({ space: 8 }) {
              Text(this.legalType === 0 ? '看用户协议' : '看隐私政策')
                .fontSize(10)
                .fontColor(Theme.QUANTUM_BLUE)
                .onClick((): void => { this.legalType = this.legalType === 0 ? 1 : 0; })
              Blank()
            }
            .width('100%')

            if (this.legalOnly) {
              Button('关闭')
                .width('100%')
                .type(ButtonType.Capsule)
                .fontSize(12)
                .fontColor('#FFFFFF')
                .backgroundColor(Theme.QUANTUM_BLUE)
                .onClick((): void => { this.showPrivacy = false; this.legalOnly = false; })
            } else {
            Row({ space: 10 }) {
              Button('不同意并退出')
                .layoutWeight(1)
                .type(ButtonType.Capsule)
                .fontSize(12)
                .fontColor(Theme.TEXT_SECONDARY)
                .backgroundColor(Theme.GLASS_STRONG)
                .border({ width: 1, color: Theme.GLASS_BORDER })
                .onClick((): void => { this.declinePrivacy(); })
              Button('同意并继续')
                .layoutWeight(1)
                .type(ButtonType.Capsule)
                .fontSize(12)
                .fontColor('#FFFFFF')
                .backgroundColor(Theme.QUANTUM_BLUE)
                .onClick((): void => { this.agreePrivacy(); })
            }
            .width('100%')
            }
          }
          .padding(18)
          .width('92%')
          .height('82%')
          .backgroundColor(Theme.BG_DEEP)
          .borderRadius(22)
          .border({ width: 1, color: Theme.GLASS_BORDER })
          .shadow({ radius: 30, color: Theme.SHADOW_STRONG, offsetY: 12 })
        }
        .width('100%')
        .height('100%')
        .justifyContent(FlexAlign.Center)
        .backgroundColor('rgba(15,23,42,0.45)')
        .expandSafeArea([SafeAreaType.SYSTEM], [SafeAreaEdge.TOP, SafeAreaEdge.BOTTOM])
        .zIndex(100)
      }

      if (this.showGuide) {
        Column() {
          Column({ space: 14 }) {
            Row() {
              Column({ space: 3 }) {
                Text('欢迎使用 闻简')
                  .fontSize(22)
                  .fontWeight(FontWeight.Bold)
                  .fontColor(Theme.TEXT_PRIMARY)
                Text('一边开会，一边长出纪要与思维图')
                  .fontSize(12)
                  .fontColor(Theme.TEXT_SECONDARY)
              }
              .alignItems(HorizontalAlign.Start)
              Blank()
              Text('AI')
                .fontSize(11)
                .fontWeight(FontWeight.Bold)
                .fontColor(Theme.QUANTUM_BLUE)
                .textAlign(TextAlign.Center)
                .width(38)
                .height(38)
                .backgroundColor(Theme.HALO_BLUE)
                .borderRadius(19)
            }
            .width('100%')

            this.GuideRow('1', '先填接口', '设置页填豆包 AppId/Token 与 DeepSeek Key')
            this.GuideRow('2', '开始会议', '实时字幕、说话人、思维图与纪要同步生长')
            this.GuideRow('3', '看屏与导出', '连续看屏识别大屏；纪要可导出 Markdown')

            Button('开始使用')
              .width('100%')
              .type(ButtonType.Capsule)
              .fontColor('#FFFFFF')
              .backgroundColor(Theme.QUANTUM_BLUE)
              .shadow({ radius: 18, color: Theme.SHADOW_STRONG, offsetY: 8 })
              .onClick((): void => { this.dismissGuide(); })
          }
          .padding(22)
          .width('88%')
          .constraintSize({ maxWidth: 520 })
          .backgroundColor('rgba(255,255,255,0.88)')
          .backgroundBlurStyle(BlurStyle.Thick)
          .borderRadius(26)
          .border({ width: 1, color: 'rgba(255,255,255,0.95)' })
          .shadow({ radius: 34, color: 'rgba(15,23,42,0.18)', offsetY: 14 })
        }
        .width('100%')
        .height('100%')
        .justifyContent(FlexAlign.Center)
        .alignItems(HorizontalAlign.Center)
        .backgroundColor('rgba(15,23,42,0.26)')
        .expandSafeArea([SafeAreaType.SYSTEM], [SafeAreaEdge.TOP, SafeAreaEdge.BOTTOM])
        .transition(TransitionEffect.OPACITY)
      }
    }
    .width('100%')
    .height('100%')
    .backgroundColor(Theme.BG_DEEP)
    // 根容器延展到系统安全区（状态栏/底部手势区），子布局仍保持安全区内
    .expandSafeArea([SafeAreaType.SYSTEM], [SafeAreaEdge.TOP, SafeAreaEdge.BOTTOM])
  }

  @Builder
  NavButton(index: number) {
    Column({ space: 2 }) {
      Image(this.tabIcon(index))
        .width(17)
        .height(17)
        .fillColor(this.current === index ? Theme.QUANTUM_BLUE : Theme.TEXT_TERTIARY)
      Text(TABS[index])
        .fontSize(10)
        .maxLines(1)
        .textOverflow({ overflow: TextOverflow.Ellipsis })
        .fontWeight(this.current === index ? FontWeight.Medium : FontWeight.Normal)
        .fontColor(this.current === index ? Theme.QUANTUM_BLUE : Theme.TEXT_SECONDARY)
    }
    .layoutWeight(1)
    .height(46)
    .justifyContent(FlexAlign.Center)
    .padding({ left: 2, right: 2 })
    .backgroundColor(this.current === index ? 'rgba(47,107,255,0.10)' : Color.Transparent)
    .borderRadius(14)
    .clip(true)
    .animation({ duration: 240, curve: Curve.EaseOut })
    .onClick((): void => {
      this.jumpTab(index);
    })
  }

  @Builder
  MoreButton() {
    Column({ space: 2 }) {
      Row({ space: 3 }) {
        Circle({ width: 3, height: 3 })
          .fill(this.isMoreActive() ? Theme.QUANTUM_BLUE : Theme.TEXT_TERTIARY)
        Circle({ width: 3, height: 3 })
          .fill(this.isMoreActive() ? Theme.QUANTUM_BLUE : Theme.TEXT_TERTIARY)
        Circle({ width: 3, height: 3 })
          .fill(this.isMoreActive() ? Theme.QUANTUM_BLUE : Theme.TEXT_TERTIARY)
      }
      .height(17)
      .justifyContent(FlexAlign.Center)
      Text('更多')
        .fontSize(10)
        .maxLines(1)
        .fontWeight(this.isMoreActive() ? FontWeight.Medium : FontWeight.Normal)
        .fontColor(this.isMoreActive() ? Theme.QUANTUM_BLUE : Theme.TEXT_SECONDARY)
    }
    .layoutWeight(1)
    .height(46)
    .justifyContent(FlexAlign.Center)
    .padding({ left: 2, right: 2 })
    .backgroundColor(this.isMoreActive() ? 'rgba(47,107,255,0.10)' : Color.Transparent)
    .borderRadius(14)
    .clip(true)
    .animation({ duration: 240, curve: Curve.EaseOut })
    .onClick((): void => {
      this.showMore = !this.showMore;
    })
  }

  @Builder
  GuideRow(index: string, title: string, desc: string) {
    Row({ space: 12 }) {
      Text(index)
        .fontSize(12)
        .fontWeight(FontWeight.Bold)
        .fontColor(Theme.QUANTUM_BLUE)
        .textAlign(TextAlign.Center)
        .width(26)
        .height(26)
        .backgroundColor(Theme.HALO_BLUE)
        .borderRadius(13)
      Column({ space: 2 }) {
        Text(title)
          .fontSize(13)
          .fontWeight(FontWeight.Medium)
          .fontColor(Theme.TEXT_PRIMARY)
        Text(desc)
          .fontSize(11)
          .fontColor(Theme.TEXT_SECONDARY)
          .lineHeight(16)
      }
      .alignItems(HorizontalAlign.Start)
      .layoutWeight(1)
    }
    .width('100%')
  }

  @Builder
  Blob(color: string, size: number, x: number, y: number) {
    Column()
      .width(size)
      .height(size)
      .borderRadius(size / 2)
      .backgroundColor(color)
      .opacity(0.55)
      .blur(90)
      .offset({ x: x, y: y })
  }
}
