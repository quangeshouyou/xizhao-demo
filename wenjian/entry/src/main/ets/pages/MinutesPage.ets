// 纪要页：实时要点流 + 结构化纪要 + Markdown 导出（浅色毛玻璃）。
import { MeetingMinutes, Meeting, MeetingState, ChunkSummary, TopicSection, DecisionItem, ActionItemDraft, UtteranceBlock, DomainType, MeetingNature } from '../data/Models';
import { Theme } from '../theme/Theme';
import { ApiConfig } from '../adapters/ApiConfig';
import { Clipboard } from '../common/Clipboard';
import { VideoPage } from './VideoPage';
import { FileUtil } from '../common/FileUtil';
import { meetingContext } from '../agents/MeetingContext';
import { meetingRepo, MeetingMeta } from '../data/MeetingRepository';
import { agentBus } from '../agents/AgentBus';
import { eventBus, Topics } from '../common/EventBus';
import { presenceReporter } from '../common/PresenceReporter';
import { MinutesCard } from '../components/MinutesCard';
import { PageHeader } from '../components/PageHeader';
import { ExportService } from '../common/ExportService';
import { DocxExport } from '../common/DocxExport';
import { SummaryExporter } from '../export/SummaryExporter';
import { common, Want } from '@kit.AbilityKit';
import { promptAction } from '@kit.ArkUI';
import { fileUri, fileIo } from '@kit.CoreFileKit';
import { image } from '@kit.ImageKit';
import { util } from '@kit.ArkTS';
import {
  getMeetingTemplate, templateLabel, templateSubtitle, exportFileName
} from '../components/MeetingTemplateUtil';
import { QcAlertPanel } from '../components/QcAlertPanel';
import { qcEngine } from '../qc/QcEngine';
import { qcFormatTime, qcSeverityLabel, qcStatusTag } from '../qc/QcTypes';
import { stepReporter, refs1 } from '../common/StepReporter';
import { SimpleDataSource } from '../common/SimpleDataSource';
import { agentClient } from '../agent/AgentClient';
import { agentRepo } from '../agent/AgentRepository';
import { AgentReflectIteration, AgentReflectResult, agentErrorMessage } from '../agent/AgentTypes';

interface PdfSection {
  key: string;
  title: string;
  body: string;
}

/** 旧版空白 PDF 约 808 字节：小于该阈值的 PDF 视为无效/空白页，需要从源数据重新生成 */
const PDF_MIN_VALID_BYTES: number = 1024;

@Component
export struct MinutesPage {
  @State private minutes: MeetingMinutes | null = null;
  @State private finalSummary: string = '';
  @State private exportFiles: string[] = [];
  @State private showVideo: boolean = false;
  @State private markdown: string = '';
  @State private summaries: ChunkSummary[] = [];
  @State private appeared: boolean = false;
  @State private pendingSave: boolean = false;
  @State private durationText: string = '0 分钟';
  @State private utteranceCount: number = 0;
  @State private topicCount: number = 0;
  @State private actionCount: number = 0;
  @State private gapAnalysis: string[] = [];
  @State private remindersScheduled: number = 0;
  @State private history: MeetingMeta[] = [];
  // 历史会议列表数据源：与 history 同步，供 LazyForEach 增量渲染
  private historyDS: SimpleDataSource<MeetingMeta> = new SimpleDataSource<MeetingMeta>();
  @State private showHistory: boolean = false;
  @State private mergeMode: boolean = false;
  @State private selectedIds: string[] = [];
  /** 历史会议删除二次确认 id（空串表示无待确认删除） */
  @State private historyDeleteId: string = '';
  @State private qcActive: number = 0;
  // AI 深度复核（POST /agent/reflect · Reflexion）
  @State private reflectBusy: boolean = false;
  @State private reflectResult: AgentReflectResult | null = null;
  @State private reflectError: string = '';
  /** 当前展开的评审轮次（-1 表示全部折叠） */
  @State private reflectExpanded: number = -1;

  private minutesSub: (p: Record<string, Object>) => void = (): void => {
    this.minutes = meetingContext.minutes;
    this.refreshStats();
  };
  private summarySub: (p: Record<string, Object>) => void = (): void => {
    this.summaries = meetingContext.summaries.slice();
    this.refreshStats();
  };
  private mdSub: (p: Record<string, Object>) => void = (p): void => {
    this.markdown = (p['markdown'] as string) ?? '';
    if (this.pendingSave && this.markdown.length > 0) {
      this.pendingSave = false;
      this.saveMarkdown(this.markdown);
    }
  };

  private exportSub: (p: Record<string, Object>) => void = (): void => {
    this.exportFiles = meetingContext.exportFiles;
    this.persistExports();
  };

  /** 导出记录写回会议快照，历史会议也能看到并重新打开已导出文件 */
  private persistExports(): void {
    const m: Meeting | null = meetingContext.meeting;
    if (m === null || !FileUtil.isReady()) {
      return;
    }
    meetingRepo.saveSnapshot(m.id, meetingContext.snapshot()).catch((e: Error): void => {
      console.error(`[Minutes] persist exports: ${JSON.stringify(e)}`);
    });
  }

  private summaryFinalSub: (p: Record<string, Object>) => void = (): void => {
    this.finalSummary = meetingContext.finalSummary;
    this.minutes = meetingContext.minutes;
  };

  private gapSub: (p: Record<string, Object>) => void = (): void => {
    this.gapAnalysis = meetingContext.gapAnalysis.slice();
    this.remindersScheduled = meetingContext.remindersScheduled;
  };

  private qcSub: (p: Record<string, Object>) => void = (p): void => {
    this.qcActive = qcEngine.activeCount();
  };

  /** 异步恢复快照完成后同步纪要/统计/质控，避免页面停在“暂无会议纪要” */
  private restoredSub: (p: Record<string, Object>) => void = (p): void => {
    if (p['restored'] !== true) {
      return;
    }
    this.minutes = meetingContext.minutes;
    this.finalSummary = meetingContext.finalSummary;
    this.gapAnalysis = meetingContext.gapAnalysis.slice();
    this.remindersScheduled = meetingContext.remindersScheduled;
    this.exportFiles = meetingContext.exportFiles;
    this.summaries = meetingContext.summaries.slice();
    this.markdown = '';
    this.reflectResult = null;
    this.reflectError = '';
    this.reflectExpanded = -1;
    qcEngine.setTemplate(meetingContext.meetingTemplate);
    qcEngine.restoreFromContext();
    this.qcActive = qcEngine.activeCount();
    this.refreshStats();
  };

  /** 案件切换时同步黑板中最新纪要与统计（页面不缓存案件，但保持一致刷新） */
  private caseChangedSub: (p: Record<string, Object>) => void = (): void => {
    this.minutes = meetingContext.minutes;
    this.summaries = meetingContext.summaries.slice();
    this.gapAnalysis = meetingContext.gapAnalysis.slice();
    this.remindersScheduled = meetingContext.remindersScheduled;
    this.refreshStats();
  };

  private fmtTime(ms: number): string {
    const d: Date = new Date(ms);
    const p2 = (n: number): string => n < 10 ? `0${n}` : `${n}`;
    return `${d.getFullYear()}-${p2(d.getMonth() + 1)}-${p2(d.getDate())} ${p2(d.getHours())}:${p2(d.getMinutes())}`;
  }

  /** 步骤上报（minutes 功能，带当前会议/案件关联） */
  private track(step: string, status: string, detail?: Record<string, Object>,
    refs?: Record<string, string>): void {
    try {
      const r: Record<string, string> = refs !== undefined ? refs : {};
      const mid: string = meetingContext.meeting !== null ? meetingContext.meeting.id : '';
      if (mid.length > 0) {
        r['meetingId'] = mid;
      }
      stepReporter.step('minutes', step, meetingContext.caseId, meetingContext.caseTitle, status, detail, r);
    } catch (e) {
      // 忽略
    }
  }

  /** 同步历史会议状态与数据源，保证 LazyForEach 刷新 */
  private applyHistory(list: MeetingMeta[]): void {
    this.history = list;
    this.historyDS.setData(list);
  }

  private async toggleHistory(): Promise<void> {
    if (!this.showHistory) {
      this.applyHistory(await meetingRepo.listMeetings());
    }
    this.showHistory = !this.showHistory;
    this.track(this.showHistory ? 'history_opened' : 'history_closed', 'ok');
  }

  /** 当前是否有正在进行的会议（进行中时不得用历史快照覆盖黑板） */
  private meetingActive(): boolean {
    const s: MeetingState | undefined = meetingContext.meeting?.state;
    return s === MeetingState.PREPARING || s === MeetingState.RECORDING ||
      s === MeetingState.PAUSED || s === MeetingState.FINALIZING;
  }

  private async openHistory(meta: MeetingMeta): Promise<void> {
    if (this.meetingActive()) {
      promptAction.showToast({ message: '会议进行中，请先结束会议再打开历史' });
      return;
    }
    const snap: string = await meetingRepo.loadSnapshot(meta.id);
    if (snap.length === 0) {
      promptAction.showToast({ message: '该会议没有可用存档' });
      return;
    }
    meetingContext.restore(snap);
    await meetingRepo.setActiveId(meta.id);
    qcEngine.setTemplate(meetingContext.meetingTemplate);
    qcEngine.restoreFromContext();
    this.qcActive = qcEngine.activeCount();
    this.minutes = meetingContext.minutes;
    this.finalSummary = meetingContext.finalSummary;
    this.gapAnalysis = meetingContext.gapAnalysis.slice();
    this.remindersScheduled = meetingContext.remindersScheduled;
    this.summaries = meetingContext.summaries.slice();
    this.exportFiles = meetingContext.exportFiles.slice();
    this.refreshStats();
    this.showHistory = false;
    // 通知发言页刷新（切到会议页时能看到这场的逐字稿）；restored=true 让会议页同步标题/时长/状态
    eventBus.emit(Topics.CONTEXT_CHANGED, { transcriptUpdated: true, restored: true });
    promptAction.showToast({ message: `已打开：${meta.title}` });
    this.track('history_opened', 'ok', undefined, refs1('meetingId', meta.id));
  }

  private async removeHistory(meta: MeetingMeta): Promise<void> {
    await meetingRepo.deleteMeeting(meta.id);
    this.applyHistory(await meetingRepo.listMeetings());
    promptAction.showToast({ message: '已删除' });
    this.track('deleted', 'ok', undefined, refs1('meetingId', meta.id));
  }

  private toggleSelect(id: string): void {
    const i: number = this.selectedIds.indexOf(id);
    if (i >= 0) {
      this.selectedIds.splice(i, 1);
    } else {
      this.selectedIds.push(id);
    }
  }

  private async mergeSelected(): Promise<void> {
    if (this.selectedIds.length < 2) {
      promptAction.showToast({ message: '请至少选择两场会议' });
      return;
    }
    if (this.meetingActive()) {
      promptAction.showToast({ message: '会议进行中，请先结束会议再合并' });
      return;
    }
    const snaps: string[] = [];
    const ids: string[] = this.selectedIds.slice();
    for (const id of ids) {
      const s: string = await meetingRepo.loadSnapshot(id);
      if (s.length > 0) {
        snaps.push(s);
      }
    }
    if (snaps.length < 2) {
      promptAction.showToast({ message: '所选会议缺少存档' });
      return;
    }
    meetingContext.mergeSnapshots(snaps);
    // 合并会议写入历史索引并设为活动会议，避免重启/崩溃后丢失合并结果
    const mergedMeeting: Meeting | null = meetingContext.meeting;
    if (mergedMeeting !== null) {
      await meetingRepo.upsertMeeting({
        id: mergedMeeting.id, title: mergedMeeting.title,
        createdAt: mergedMeeting.createdAt, durationMs: 0
      });
      try {
        await meetingRepo.saveSnapshot(mergedMeeting.id, meetingContext.snapshot());
      } catch (e) {
        console.error(`[Minutes] merge snapshot: ${JSON.stringify(e)}`);
      }
    }
    this.minutes = meetingContext.minutes;
    this.summaries = meetingContext.summaries.slice();
    this.gapAnalysis = [];
    this.remindersScheduled = 0;
    qcEngine.setTemplate(meetingContext.meetingTemplate);
    qcEngine.restoreFromContext();
    this.qcActive = qcEngine.activeCount();
    this.mergeMode = false;
    this.selectedIds = [];
    this.showHistory = false;
    this.refreshStats();
    eventBus.emit(Topics.CONTEXT_CHANGED, { transcriptUpdated: true, restored: true });
    const fin = agentBus.createMessage('ui', 'orchestrator', Topics.MINUTES_FINALIZE, {});
    agentBus.dispatch(fin).catch((e: Object): void => {
      console.error(`[Minutes] merge finalize: ${this.errText(e)}`);
      promptAction.showToast({ message: `合并完成，但纪要生成异常：${this.errText(e)}` });
    });
    promptAction.showToast({ message: `已合并 ${snaps.length} 场，正在重新生成纪要…` });
    const dm: Record<string, Object> = {};
    dm['count'] = snaps.length;
    this.track('merged', 'ok', dm);
  }


  aboutToAppear(): void {
    // 仅当当前确实位于纪要页时上报查看活动（避免 Tabs 预挂载时误覆盖当前页态势）
    if (presenceReporter.getPage() === 'minutes') {
      presenceReporter.setActivity('minutes');
    }
    eventBus.on(Topics.MINUTES_READY, this.minutesSub);
    eventBus.on(Topics.MINUTES_UPDATED, this.minutesSub);
    eventBus.on(Topics.FINAL_SUMMARY_READY, this.summaryFinalSub);
    eventBus.on(Topics.SUMMARY_EXPORT_READY, this.exportSub);
    eventBus.on(Topics.SUMMARY_READY, this.summarySub);
    eventBus.on('minutes.markdown', this.mdSub);
    eventBus.on(Topics.GAP_ANALYSIS_READY, this.gapSub);
    eventBus.on(Topics.QC_ALERT, this.qcSub);
    eventBus.on(Topics.CASE_CHANGED, this.caseChangedSub);
    eventBus.on(Topics.CONTEXT_CHANGED, this.restoredSub);
    this.minutes = meetingContext.minutes;
    this.summaries = meetingContext.summaries.slice();
    this.gapAnalysis = meetingContext.gapAnalysis.slice();
    this.remindersScheduled = meetingContext.remindersScheduled;
    this.finalSummary = meetingContext.finalSummary;
    this.exportFiles = meetingContext.exportFiles.slice();
    this.qcActive = qcEngine.activeCount();
    this.refreshStats();
    setTimeout((): void => { this.appeared = true; }, 40);
  }

  aboutToDisappear(): void {
    eventBus.off(Topics.MINUTES_READY, this.minutesSub);
    eventBus.off(Topics.MINUTES_UPDATED, this.minutesSub);
    eventBus.off(Topics.FINAL_SUMMARY_READY, this.summaryFinalSub);
    eventBus.off(Topics.SUMMARY_EXPORT_READY, this.exportSub);
    eventBus.off(Topics.SUMMARY_READY, this.summarySub);
    eventBus.off('minutes.markdown', this.mdSub);
    eventBus.off(Topics.GAP_ANALYSIS_READY, this.gapSub);
    eventBus.off(Topics.QC_ALERT, this.qcSub);
    eventBus.off(Topics.CASE_CHANGED, this.caseChangedSub);
    eventBus.off(Topics.CONTEXT_CHANGED, this.restoredSub);
  }

  private addExportFile(uri: string): void {
    if (uri.length === 0) {
      return;
    }
    const next: string[] = meetingContext.exportFiles.slice();
    if (next.indexOf(uri) < 0) {
      next.push(uri);
    }
    meetingContext.exportFiles = next;
    this.exportFiles = next;
    eventBus.emit(Topics.SUMMARY_EXPORT_READY, { count: next.length });
  }

  private errText(e: Object): string {
    if (e instanceof Error) {
      const msg: string = (e as Error).message;
      if (msg === 'EXPORT_CANCELLED') {
        return '已取消保存';
      }
      return msg.length > 0 ? msg : '未知错误';
    }
    try {
      const s: string = JSON.stringify(e);
      return s.length > 0 ? s : `${e}`;
    } catch (err) {
      return `${e}`;
    }
  }

  private async saveDocx(): Promise<void> {
    const m: MeetingMinutes | null = meetingContext.minutes;
    if (m === null) {
      promptAction.showToast({ message: '请先结束会议生成纪要' });
      return;
    }
    try {
      const ctx: common.UIAbilityContext = getContext(this) as common.UIAbilityContext;
      const bytes: Uint8Array = DocxExport.build(m);
      const uri: string = await ExportService.saveBytes(ctx, exportFileName('docx'), bytes);
      this.addExportFile(uri);
      promptAction.showToast({ message: `已导出 Word：${uri}` });
      const dd: Record<string, Object> = {};
      dd['format'] = 'docx';
      this.track('exported', 'ok', dd, refs1('evidenceRef', this.fileName(uri)));
    } catch (e) {
      console.error(`[Minutes] docx failed: ${JSON.stringify(e)}`);
      promptAction.showToast({ message: `Word 导出失败：${this.errText(e)}` });
      const dd: Record<string, Object> = {};
      dd['format'] = 'docx';
      this.track('exported', 'failed', dd);
    }
  }

  private async saveMarkdown(text: string): Promise<void> {
    try {
      const ctx: common.UIAbilityContext = getContext(this) as common.UIAbilityContext;
      const uri: string = await ExportService.saveText(ctx, exportFileName('md'), text);
      this.addExportFile(uri);
      promptAction.showToast({ message: `已导出：${uri}` });
      const dd: Record<string, Object> = {};
      dd['format'] = 'md';
      this.track('exported', 'ok', dd, refs1('evidenceRef', this.fileName(uri)));
    } catch (e) {
      console.error(`[Minutes] export failed: ${JSON.stringify(e)}`);
      promptAction.showToast({ message: `Markdown 导出失败：${this.errText(e)}` });
      const dd: Record<string, Object> = {};
      dd['format'] = 'md';
      this.track('exported', 'failed', dd);
    }
  }

  /** 智能综合后的 PPTX（内置 OOXML 模板填充） */
  private async savePptx(): Promise<void> {
    if (meetingContext.minutes === null) {
      promptAction.showToast({ message: '请先结束会议生成纪要' });
      return;
    }
    try {
      promptAction.showToast({ message: '正在生成 PPTX…' });
      const path: string = await SummaryExporter.exportPptx();
      const bytes: Uint8Array = new Uint8Array(FileUtil.readBytes(path));
      const ctx: common.UIAbilityContext = getContext(this) as common.UIAbilityContext;
      const uri: string = await ExportService.saveBytes(ctx, exportFileName('pptx'), bytes);
      this.addExportFile(uri);
      promptAction.showToast({ message: `已导出 PPTX：${uri}` });
      const dd: Record<string, Object> = {};
      dd['format'] = 'pptx';
      this.track('exported', 'ok', dd, refs1('evidenceRef', this.fileName(uri)));
    } catch (e) {
      const msg: string = this.errText(e);
      console.error(`[Minutes] pptx failed: ${msg}`);
      promptAction.showToast({ message: `PPTX 导出失败：${msg}` });
      const dd: Record<string, Object> = {};
      dd['format'] = 'pptx';
      this.track('exported', 'failed', dd);
    }
  }

  /** 完整 PDF：用 WebView 打印当前综合总结与纪要（纪要未完成时用实时要点兜底） */
  private escHtml(s: string): string {
    return s.replace(/&/g, '&amp;').replace(/</g, '&lt;').replace(/>/g, '&gt;');
  }

  private speakerOfChunk(chunkId: string): string {
    const u: UtteranceBlock | undefined =
      meetingContext.utterances.find((x: UtteranceBlock): boolean => x.utteranceId === chunkId);
    return u !== undefined ? meetingContext.speakerName(u.speakerIndex) : '';
  }

  private clock(ms: number): string {
    const total: number = Math.max(0, Math.floor(ms / 1000));
    const mm: number = Math.floor(total / 60);
    const ss: number = total % 60;
    return `${mm < 10 ? '0' : ''}${mm}:${ss < 10 ? '0' : ''}${ss}`;
  }

  /** 图片压缩为 JPEG base64（最长边 1000px），供 HTML 内嵌 */
  private async imageDataUri(path: string): Promise<string> {
    try {
      const f = fileIo.openSync(path, fileIo.OpenMode.READ_ONLY);
      try {
        const src = image.createImageSource(f.fd);
        const info: image.ImageInfo = await src.getImageInfo();
        let w: number = info.size.width;
        let h: number = info.size.height;
        const maxW: number = 1000;
        if (w > maxW) {
          h = Math.round(h * maxW / w);
          w = maxW;
        }
        const pm: image.PixelMap = await src.createPixelMap({
          desiredSize: { width: w, height: h }
        } as image.DecodingOptions);
        const packer: image.ImagePacker = image.createImagePacker();
        const ab: ArrayBuffer = await packer.packing(pm, { format: 'image/jpeg', quality: 72 } as image.PackingOption);
        await packer.release();
        pm.release();
        src.release();
        const b64: string = new util.Base64Helper().encodeToStringSync(new Uint8Array(ab));
        return b64.length > 0 ? `data:image/jpeg;base64,${b64}` : '';
      } finally {
        fileIo.closeSync(f);
      }
    } catch (e) {
      console.error(`[PDF] image ${path}: ${JSON.stringify(e)}`);
      return '';
    }
  }

  private async requestPdf(): Promise<void> {
    const esc = (s: string): string => this.escHtml(s);
    const m: MeetingMinutes | null = meetingContext.minutes;
    if (m === null && this.summaries.length === 0 && meetingContext.utterances.length === 0) {
      promptAction.showToast({ message: '请先结束会议生成纪要' });
      return;
    }
    const meeting = meetingContext.meeting;
    const tplId: string = getMeetingTemplate();
    const tplLabel: string = templateLabel(tplId);
    const rawTitle: string = meeting !== null ? meeting.title : '会议总结';
    const title: string = esc(tplId === 'general' ? rawTitle : `${tplLabel} · ${rawTitle}`);
    const startAt: number = meeting !== null ? meeting.createdAt : Date.now();
    const dateText: string = new Date().toLocaleString();
    const overview: string = m !== null ? m.overview : '会议纪要在整理中，以下为实时要点。';
    const summaryText: string = meetingContext.finalSummary.length > 0
      ? esc(meetingContext.finalSummary).replace(/\n/g, '<br/>')
      : esc(overview);

    // 议题（带来源说话人智能标注）
    let topicsHtml: string = '';
    const topicList: TopicSection[] = m !== null ? m.topics : [];
    if (topicList.length > 0) {
      for (let i: number = 0; i < topicList.length; i++) {
        const t: TopicSection = topicList[i];
        const sps: string[] = [];
        for (const cid of t.sourceChunkIds) {
          const sp: string = this.speakerOfChunk(cid);
          if (sp.length > 0 && sps.indexOf(sp) < 0) {
            sps.push(sp);
          }
        }
        const spText: string = sps.length > 0 ? `　<span class="tag">发言人：${esc(sps.join('、'))}</span>` : '';
        const pts: string = t.keyPoints.map((p: string): string => `<li>${esc(p)}</li>`).join('');
        topicsHtml += `<div class="topic"><div class="topic-h">${i + 1}. ${esc(t.title)}${spText}</div><ul>${pts}</ul></div>`;
      }
    } else {
      for (const s of this.summaries) {
        const pts: string = s.keyPoints.map((p: string): string => `<li>${esc(p)}</li>`).join('');
        topicsHtml += `<div class="topic"><div class="topic-h">${esc(s.topic)}　<span class="tag">${esc(this.speakerOfChunk(s.chunkId))}</span></div><ul>${pts}</ul></div>`;
      }
    }
    if (topicsHtml.length === 0) {
      topicsHtml = '<p>暂无议题。</p>';
    }

    const decList: DecisionItem[] = m !== null ? m.decisions : [];
    const decisionsHtml: string = decList.length > 0
      ? decList.map((d: DecisionItem): string => `<li>${esc(d.text)}</li>`).join('')
      : '<li>未形成明确决议</li>';

    const actList: ActionItemDraft[] = m !== null ? m.actionItems : meetingContext.actionItems;
    let actionsHtml: string = '';
    if (actList.length > 0) {
      let rows: string = '';
      for (let i: number = 0; i < actList.length; i++) {
        const a: ActionItemDraft = actList[i];
        const owner: string = a.ownerName.length > 0 && a.ownerName !== '待确认' ? a.ownerName : '待确认';
        rows += `<tr><td>${i + 1}</td><td>${esc(a.description)}</td><td>${esc(owner)}</td><td>${esc(a.dueText.length > 0 ? a.dueText : '待定')}</td></tr>`;
      }
      actionsHtml = `<table><thead><tr><th style="width:36px">#</th><th>事项</th><th style="width:110px">负责人</th><th style="width:120px">时限</th></tr></thead><tbody>${rows}</tbody></table>`;
    } else {
      actionsHtml = '<p>无待办事项。</p>';
    }

    const gaps: string[] = meetingContext.gapAnalysis;
    const gapHtml: string = gaps.length > 0
      ? `<ul>${gaps.map((g: string): string => `<li>${esc(g)}</li>`).join('')}</ul>`
      : '<p>未发现结构性缺口。</p>';

    const qcAlerts = qcEngine.alerts();
    let qcHtml: string = '';
    if (qcAlerts.length === 0) {
      qcHtml = '<p>未发现质控提示。</p>';
    } else {
      let qcItems: string = '';
      for (const qa of qcAlerts) {
        const qaStatus: string = ` ${qcStatusTag(qa.status)}`;
        const qaSug: string = qa.suggestion.length > 0 ? `；建议：${esc(qa.suggestion)}` : '';
        qcItems += `<li>【${qcSeverityLabel(qa.severity)}】${esc(qa.ruleId)} ${esc(qa.ruleName)}（${qcFormatTime(qa.timeMs)}）：${esc(qa.detail)}${qaSug}${qaStatus}</li>`;
      }
      qcHtml = `<ul>${qcItems}</ul>`;
    }

    let transcript: string = '';
    for (const u of meetingContext.utterances) {
      if (!u.isFinal || u.displayText.trim().length === 0) {
        continue;
      }
      const t: string = this.clock(u.startTimeMs - startAt);
      transcript += `<p class="line"><span class="t">${t}</span><span class="spk">${esc(meetingContext.speakerName(u.speakerIndex))}</span>${esc(u.displayText)}</p>`;
    }
    const transcriptHtml: string = transcript.length > 0 ? transcript : '<p>暂无逐字稿。</p>';

    const imgList = meetingContext.mediaImages.slice(-10);
    let gallery: string = '';
    let total: number = 0;
    let idx: number = 0;
    for (const mi of imgList) {
      if (total > 7 * 1024 * 1024) {
        break;
      }
      const uri: string = await this.imageDataUri(mi.path);
      if (uri.length === 0) {
        continue;
      }
      total += uri.length;
      idx++;
      gallery += `<figure><img src="${uri}"/><figcaption>图${idx}　${esc(mi.caption)}　<span class="tag">${this.clock(mi.at - startAt)}</span></figcaption></figure>`;
    }
    // —— 按会议内容自适应：主题色 / 封面定位 / 章节顺序 ——
    let accent: string = '#2f6bff';
    let subtitle: string = templateSubtitle(tplId);
    const nature: MeetingNature = meetingContext.meetingNature;
    if (nature === 'review') { accent = '#2f6bff'; subtitle = '决策纪要'; }
    else if (nature === 'training') { accent = '#0f7a5a'; subtitle = '培训复盘报告'; }
    else if (nature === 'retro') { accent = '#6b46ff'; subtitle = '复盘总结'; }
    else if (nature === 'sales') { accent = '#e07b00'; subtitle = '商务会谈纪要'; }
    else if (nature === 'client_visit') { accent = '#0aa3a3'; subtitle = '客户交流纪要'; }
    else if (nature === 'global') { accent = '#3f51b5'; subtitle = '全局会议纪要'; }
    const domain: DomainType = meeting !== null ? meeting.domain : 'general';
    if (domain === 'legal') accent = '#1d4ed8';
    else if (domain === 'finance') accent = '#0f7a5a';
    else if (domain === 'tech') accent = '#5b3df5';
    else if (domain === 'medical') accent = '#0aa3a3';
    else if (domain === 'education') accent = '#0f7a5a';

    const decisionsCount: number = decList.length;
    const actionsCount: number = actList.length;
    const gapsCount: number = gaps.length;
    const secMap: Map<string, PdfSection> = new Map<string, PdfSection>();
    secMap.set('summary', { key: 'summary', title: '智能摘要', body: `<div>${summaryText.length > 0 ? summaryText : '（暂无摘要）'}</div>` });
    secMap.set('topics', { key: 'topics', title: '议题与讨论', body: topicsHtml });
    if (decisionsCount > 0) {
      secMap.set('decisions', { key: 'decisions', title: '决议事项', body: `<ul>${decisionsHtml}</ul>` });
    }
    if (actionsCount > 0) {
      secMap.set('actions', { key: 'actions', title: '待办与责任分工', body: actionsHtml });
    }
    if (gapsCount > 0) {
      secMap.set('gaps', { key: 'gaps', title: '风险与流程缺口', body: gapHtml });
    }
    if (idx > 0) {
      secMap.set('gallery', { key: 'gallery', title: '现场与画面', body: `<div class="gallery">${gallery}</div>` });
    }
    secMap.set('qc', { key: 'qc', title: '质控审查提示', body: qcHtml });
    secMap.set('record', { key: 'record', title: '完整会议记录', body: transcriptHtml });

    let order: string[] = ['summary', 'topics', 'decisions', 'actions', 'gaps', 'qc', 'gallery', 'record'];
    if (decisionsCount >= 3 || actionsCount >= 3) {
      order = ['summary', 'decisions', 'actions', 'topics', 'gaps', 'qc', 'gallery', 'record'];
    }
    if (gapsCount >= 2) {
      order = order.filter((k: string): boolean => k !== 'gaps');
      order.splice(1, 0, 'gaps');
    }
    order = order.filter((k: string): boolean => secMap.has(k));
    const cnNums: string[] = ['一', '二', '三', '四', '五', '六', '七', '八'];
    let bodyHtml: string = '';
    let num: number = 1;
    for (const k of order) {
      const s: PdfSection | undefined = secMap.get(k);
      if (s === undefined) {
        continue;
      }
      const cn: string = num - 1 < cnNums.length ? cnNums[num - 1] : `${num}`;
      bodyHtml += `<h2><span class="hn" style="background:${accent}">${cn}</span>${s.title}</h2>${s.body}`;
      num++;
    }
    const focusParts: string[] = [];
    if (decisionsCount > 0) focusParts.push(`决议 ${decisionsCount} 项`);
    if (actionsCount > 0) focusParts.push(`待办 ${actionsCount} 项`);
    if (gapsCount > 0) focusParts.push(`风险/缺口 ${gapsCount} 项`);
    if (idx > 0) focusParts.push(`现场画面 ${idx} 张`);
    const focusLine: string = focusParts.length > 0 ? `本次重点：${focusParts.join('，')}` : '本次会议以沟通与信息同步为主';

    const html: string = `<!doctype html><html><head><meta charset="utf-8"><style>
      @page{margin:18mm 16mm}
      *{box-sizing:border-box}
      body{font-family:'HarmonyOS Sans','PingFang SC',sans-serif;color:#1a1a1a;line-height:1.85;font-size:14px}
      .cover{height:236mm;display:flex;flex-direction:column;justify-content:center;text-align:center;page-break-after:always}
      .cover h1{font-size:34px;margin:0 0 14px;color:#0b1e46}
      .cover .sub{color:#5b6b8a;font-size:15px}
      .band{height:8px;width:120px;margin:0 auto 20px;border-radius:4px}
      .rule{height:5px;width:72px;margin:20px auto;border-radius:3px}
      h2{font-size:19px;color:#12307a;border-left:5px solid ${accent};padding-left:12px;margin:26px 0 10px;page-break-after:avoid;display:flex;align-items:center;gap:9px}
      h2 .hn{color:#fff;font-size:12px;width:22px;height:22px;line-height:22px;text-align:center;border-radius:6px;display:inline-block}
      .topic{margin:10px 0 14px;padding:10px 14px;background:#f5f8ff;border-radius:10px;page-break-inside:avoid}
      .topic-h{font-weight:600;color:#12307a;margin-bottom:4px}
      ul{margin:6px 0;padding-left:22px} li{margin:3px 0}
      table{width:100%;border-collapse:collapse;margin:8px 0;font-size:13px}
      th,td{border:1px solid #d6dff2;padding:7px 9px;text-align:left;vertical-align:top}
      th{background:#eaf0ff;color:#12307a}
      .tag{color:${accent};font-size:11px;font-weight:400}
      .meta{color:#888;font-size:12px;text-align:center;margin-top:12px;line-height:1.7}
      .gallery{display:flex;flex-wrap:wrap;gap:12px}
      figure{margin:0;width:48%} figure img{width:100%;border-radius:8px;border:1px solid #e3e8f4}
      figcaption{color:#666;font-size:11px;margin-top:4px}
      .line{margin:4px 0}
      .line .t{color:#9aa6c2;font-size:11px;margin-right:8px}
      .line .spk{color:${accent};font-weight:600;margin-right:8px}
      .foot{margin-top:30px;border-top:1px solid #e3e8f4;padding-top:8px;color:#999;font-size:11px}
    </style></head><body>
      <div class="cover"><div class="band" style="background:${accent}"></div><h1>${title}</h1><div class="rule" style="background:${accent}"></div>
        <div class="sub">${subtitle}</div>
        <div class="meta">${focusLine}<br/>生成时间：${dateText}<br/>发言 ${meetingContext.utterances.length} 段 · 议题 ${topicList.length} 个 · 待办 ${actionsCount} 项<br/>机器整理 · 人工确认</div></div>
      ${bodyHtml}
      <div class="foot">本报告由闻简自动生成，AI 整理内容仅供办案人员参考，最终以人工确认与正式文书为准。</div>
    </body></html>`;
    eventBus.emit(Topics.PDF_REQUEST, { html: html, fileName: exportFileName('pdf') });
    promptAction.showToast({ message: '正在生成完整 PDF…' });
    const dp: Record<string, Object> = {};
    dp['format'] = 'pdf';
    this.track('export_requested', 'started', dp);
  }

  private fileName(path: string): string {
    const i: number = path.lastIndexOf('/');
    return i >= 0 ? path.substring(i + 1) : path;
  }

  /** 系统查看器打开文件 */
  private launchViewer(path: string): void {
    try {
      const ctx: common.UIAbilityContext = getContext(this) as common.UIAbilityContext;
      // 公共目录保存返回的是 URI（file:///datashare:），沙箱路径才需要转 URI
      const uri: string = (path.startsWith('file://') || path.startsWith('content://') || path.startsWith('datashare:'))
        ? path : fileUri.getUriFromPath(path);
      let type: string = 'text/plain';
      if (path.endsWith('.pdf')) {
        type = 'application/pdf';
      } else if (path.endsWith('.pptx')) {
        type = 'application/vnd.openxmlformats-officedocument.presentationml.presentation';
      } else if (path.endsWith('.docx')) {
        type = 'application/vnd.openxmlformats-officedocument.wordprocessingml.document';
      }
      const want: Want = { action: 'ohos.want.action.viewData', uri: uri, type: type };
      ctx.startAbility(want).catch((e: Error): void => {
        console.error(`[Minutes] open file: ${JSON.stringify(e)}`);
        promptAction.showToast({ message: `打开失败：${this.errText(e)}（可在文件管理中查看）` });
      });
    } catch (e) {
      promptAction.showToast({ message: `无法打开文件：${this.errText(e)}` });
    }
  }

  /** 把 URI/沙箱路径解析为本地绝对路径（非本地 URI 原样返回） */
  private exportLocalPath(path: string): string {
    if (!path.startsWith('file://')) {
      return path;
    }
    let rest: string = path.substring(7);
    const q: number = rest.indexOf('?');
    if (q >= 0) {
      rest = rest.substring(0, q);
    }
    if (rest.startsWith('/')) {
      return rest;
    }
    if (rest.startsWith('docs/') || rest.startsWith('storage/')) {
      return `/${rest}`;
    }
    const slash: number = rest.indexOf('/');
    if (slash > 0) {
      const host: string = rest.substring(0, slash);
      if (host.indexOf('.') >= 0 || host === 'com.meetingmaster.agent') {
        return rest.substring(slash);
      }
    }
    return path;
  }

  /** 是否旧版应用沙箱内文件（系统查看器无权直接读取，需迁移或重生成） */
  private isLegacySandbox(path: string): boolean {
    const local: string = this.exportLocalPath(path);
    if (!local.startsWith('/')) {
      return false;
    }
    const dir: string = FileUtil.filesDirPath();
    return local.indexOf('/haps/entry/files/') >= 0 || local.indexOf('/data/storage/el2/base/') >= 0 ||
      (dir.length > 0 && local.indexOf(dir) === 0);
  }

  /** 本地文件大小；不存在/无法访问返回 -1 */
  private localFileSize(localPath: string): number {
    try {
      if (!localPath.startsWith('/')) {
        return -1;
      }
      if (!FileUtil.exists(localPath)) {
        return -1;
      }
      const st: fileIo.Stat = fileIo.statSync(localPath);
      return st.size;
    } catch (e) {
      return -1;
    }
  }

  /** 用旧路径替换为新导出的 URI（回写导出记录并持久化到会议快照） */
  private replaceExportFile(oldPath: string, newUri: string): void {
    const next: string[] = [];
    for (const f of meetingContext.exportFiles) {
      if (f === oldPath) {
        if (next.indexOf(newUri) < 0) {
          next.push(newUri);
        }
      } else if (next.indexOf(f) < 0) {
        next.push(f);
      }
    }
    if (next.indexOf(newUri) < 0) {
      next.push(newUri);
    }
    meetingContext.exportFiles = next;
    this.exportFiles = next;
    eventBus.emit(Topics.SUMMARY_EXPORT_READY, { count: next.length });
  }

  private removeExportFile(oldPath: string): void {
    const next: string[] = meetingContext.exportFiles.filter((f: string): boolean => f !== oldPath);
    meetingContext.exportFiles = next;
    this.exportFiles = next;
    eventBus.emit(Topics.SUMMARY_EXPORT_READY, { count: next.length });
  }

  /** 点击已生成文件：PDF 先校验文件有效性，旧失效/沙箱记录迁移或从源数据重新生成 */
  private openFile(path: string): void {
    this.openExportFile(path).catch((e: Error): void => {
      console.error(`[Minutes] openExportFile: ${JSON.stringify(e)}`);
      promptAction.showToast({ message: `无法打开文件：${this.errText(e)}` });
    });
  }

  private async openExportFile(path: string): Promise<void> {
    if (!path.toLowerCase().endsWith('.pdf')) {
      this.launchViewer(path);
      return;
    }
    const legacy: boolean = this.isLegacySandbox(path);
    const local: string = this.exportLocalPath(path);
    const checkable: boolean = legacy || (local.startsWith('/') && !local.startsWith('/storage/'));
    const size: number = checkable ? this.localFileSize(local) : -1;
    if (checkable && size < PDF_MIN_VALID_BYTES) {
      // 旧记录文件不存在或为 808B 空白 PDF：从当前会议源数据重新生成，生成后自动写回新路径
      this.removeExportFile(path);
      promptAction.showToast({
        message: size < 0 ? '旧 PDF 文件已不存在，正在从会议数据重新生成…' : '旧 PDF 为空白页，正在从会议数据重新生成…'
      });
      await this.requestPdf();
      return;
    }
    if (legacy) {
      // 旧版沙箱 PDF 内容有效但系统查看器无权读取：复制保存到公共目录并回写新路径
      try {
        const bytes: Uint8Array = new Uint8Array(FileUtil.readBytes(local));
        const ctx: common.UIAbilityContext = getContext(this) as common.UIAbilityContext;
        const newUri: string = await ExportService.saveBytes(ctx, this.fileName(path), bytes);
        this.replaceExportFile(path, newUri);
        this.launchViewer(newUri);
        return;
      } catch (e) {
        const msg: string = this.errText(e as Object);
        if (msg === '已取消保存') {
          promptAction.showToast({ message: '已取消保存' });
          return;
        }
        console.error(`[PDF] migrate legacy pdf failed: ${msg}`);
        this.removeExportFile(path);
        promptAction.showToast({ message: '旧 PDF 无法直接预览，正在从会议数据重新生成…' });
        await this.requestPdf();
        return;
      }
    }
    this.launchViewer(path);
  }

  private refreshStats(): void {
    const m = meetingContext.meeting;
    const dur: number = m !== null ? m.durationMs : 0;
    // 真实时长：0 显示 0 秒，不足 1 分钟按秒显示，避免空会议也显示“1 分钟”
    if (dur <= 0) {
      this.durationText = '0 秒';
    } else if (dur < 60000) {
      this.durationText = `${Math.max(1, Math.round(dur / 1000))} 秒`;
    } else {
      this.durationText = `${Math.round(dur / 60000)} 分钟`;
    }
    this.utteranceCount = meetingContext.utterances.length;
    if (this.minutes !== null) {
      this.topicCount = this.minutes.topics.length;
      this.actionCount = this.minutes.actionItems.length;
    } else {
      this.topicCount = this.summaries.length;
      this.actionCount = meetingContext.actionItems.length;
    }
  }

  /** 汇总当前会议纪要真实文本（不截断）；无任何纪要内容时返回空串 */
  private buildMinutesDraft(): string {
    const parts: string[] = [];
    const fs: string = meetingContext.finalSummary.trim();
    if (fs.length > 0) {
      parts.push(`【综合摘要】\n${fs}`);
    }
    const m: MeetingMinutes | null = meetingContext.minutes !== null ? meetingContext.minutes : this.minutes;
    if (m !== null) {
      const ov: string = m.overview.trim();
      if (ov.length > 0) {
        parts.push(`【纪要概述】\n${ov}`);
      }
      if (m.topics.length > 0) {
        const lines: string[] = [];
        for (let i: number = 0; i < m.topics.length; i++) {
          const t: TopicSection = m.topics[i];
          lines.push(`${i + 1}. ${t.title}`);
          for (const kp of t.keyPoints) {
            lines.push(`   - ${kp}`);
          }
        }
        parts.push(`【议题与要点】\n${lines.join('\n')}`);
      }
      if (m.decisions.length > 0) {
        const lines: string[] = [];
        for (const d of m.decisions) {
          lines.push(`- ${d.text}`);
        }
        parts.push(`【决议事项】\n${lines.join('\n')}`);
      }
      if (m.actionItems.length > 0) {
        const lines: string[] = [];
        for (const a of m.actionItems) {
          const owner: string = a.ownerName.length > 0 ? a.ownerName : '待确认';
          const due: string = a.dueText.length > 0 ? a.dueText : '待定';
          lines.push(`- ${a.description}（负责人：${owner}，时限：${due}）`);
        }
        parts.push(`【待办与分工】\n${lines.join('\n')}`);
      }
    }
    if (parts.length === 0 && this.summaries.length > 0) {
      const lines: string[] = [];
      for (const s of this.summaries) {
        lines.push(`${s.topic}`);
        for (const kp of s.keyPoints) {
          lines.push(`   - ${kp}`);
        }
      }
      parts.push(`【实时要点】\n${lines.join('\n')}`);
    }
    return parts.join('\n\n');
  }

  /** 调用 POST /agent/reflect 对当前纪要做 Reflexion 深度复核 */
  private async runReflect(): Promise<void> {
    if (this.reflectBusy) {
      return;
    }
    const draft: string = this.buildMinutesDraft();
    if (draft.length === 0) {
      promptAction.showToast({ message: '请先结束会议生成纪要后再复核' });
      const de: Record<string, Object> = {};
      de['reason'] = 'no_minutes';
      this.track('reflect_failed', 'failed', de);
      return;
    }
    this.reflectBusy = true;
    this.reflectError = '';
    this.reflectResult = null;
    this.reflectExpanded = -1;
    const ds: Record<string, Object> = {};
    ds['draftLength'] = draft.length;
    this.track('reflect_started', 'started', ds);
    try {
      const ctx: common.UIAbilityContext = getContext(this) as common.UIAbilityContext;
      await agentRepo.ensureInit(ctx);
      const cfg = agentRepo.getConfig();
      const question: string =
        '请作为资深办案审核人员审查这份会议纪要的事实一致性、遗漏、矛盾与待核实项，并给出修订版';
      const res: AgentReflectResult = await agentClient.reflect(cfg, meetingContext.caseId, question, draft, 2);
      this.reflectResult = res;
      if (!res.llm) {
        this.reflectError = res.error.length > 0 ? res.error : 'AI 深度复核不可用（后端未返回可用大模型）';
        const df: Record<string, Object> = {};
        df['llm'] = false;
        this.track('reflect_failed', 'failed', df);
        return;
      }
      if (res.final.length === 0 && res.reflections.length === 0) {
        this.reflectError = res.error.length > 0 ? res.error : '后端未返回复核结果';
        const de: Record<string, Object> = {};
        de['llm'] = true;
        this.track('reflect_failed', 'failed', de);
        return;
      }
      const dd: Record<string, Object> = {};
      dd['rounds'] = res.reflections.length;
      dd['finalLength'] = res.final.length;
      this.track('reflect_done', 'ok', dd);
    } catch (e) {
      this.reflectError = agentErrorMessage(e);
      this.track('reflect_failed', 'failed');
    } finally {
      this.reflectBusy = false;
    }
  }

  /** 复制复核结果（最终修订文本） */
  private async copyReflect(): Promise<void> {
    const res: AgentReflectResult | null = this.reflectResult;
    if (res === null || res.final.length === 0) {
      return;
    }
    try {
      await Clipboard.copy(res.final);
      promptAction.showToast({ message: '已复制复核修订结果' });
      this.track('reflect_copied', 'ok');
    } catch (e) {
      promptAction.showToast({ message: `复制失败：${this.errText(e)}` });
    }
  }

  private reflectCritiqueOf(r: AgentReflectIteration): string {
    return r.critique.trim().length > 0 ? r.critique.trim() : '（本轮未返回评审意见）';
  }

  private reflectPreview(text: string): string {
    const t: string = text.trim().replace(/\s+/g, ' ');
    return t.length > 42 ? `${t.substring(0, 42)}…` : t;
  }

  build() {
    Column({ space: 12 }) {
      Row() {
        PageHeader({
          title: '会议纪要',
          subtitle: this.qcActive > 0
            ? `实时生成 · 每条可回溯原话 · 质控待复核 ${this.qcActive}`
            : '实时生成 · 每条可回溯原话'
        })
        Blank()
      }
      .width('100%')
      .margin({ top: 4 })

      // 一键导出：智能综合后的 Word / PPTX / PDF / Markdown
      Flex({ wrap: FlexWrap.Wrap }) {
        Button('Word')
          .type(ButtonType.Capsule)
          .fontSize(12)
          .fontColor(Theme.ACCENT_PURPLE)
          .backgroundColor(Theme.GLASS_STRONG)
          .border({ width: 1, color: Theme.GLASS_BORDER })
          .margin({ right: 6, bottom: 6 })
          .onClick((): void => { this.saveDocx(); })
        Button('PPT')
          .type(ButtonType.Capsule)
          .fontSize(12)
          .fontColor(Theme.QUANTUM_BLUE)
          .backgroundColor(Theme.GLASS_STRONG)
          .border({ width: 1, color: Theme.GLASS_BORDER })
          .margin({ right: 6, bottom: 6 })
          .onClick((): void => { this.savePptx(); })
        Button('PDF')
          .type(ButtonType.Capsule)
          .fontSize(12)
          .fontColor(Theme.SUCCESS)
          .backgroundColor(Theme.GLASS_STRONG)
          .border({ width: 1, color: Theme.GLASS_BORDER })
          .margin({ right: 6, bottom: 6 })
          .onClick((): void => { this.requestPdf(); })
        Button('Markdown')
          .type(ButtonType.Capsule)
          .fontSize(12)
          .fontColor('#FFFFFF')
          .backgroundColor(Theme.QUANTUM_BLUE)
          .shadow({ radius: 16, color: Theme.SHADOW_STRONG, offsetY: 6 })
          .margin({ right: 6, bottom: 6 })
          .onClick((): void => {
            if (this.markdown.length > 0) {
              this.saveMarkdown(this.markdown);
            } else {
              this.pendingSave = true;
              const m = agentBus.createMessage('ui', 'delivery', 'minutes.export', {});
              agentBus.dispatch(m).catch((e: Object): void => {
                this.pendingSave = false;
                console.error(`[Minutes] markdown dispatch: ${this.errText(e)}`);
                promptAction.showToast({ message: `生成 Markdown 失败：${this.errText(e)}` });
              });
              promptAction.showToast({ message: '正在生成可导出的纪要…' });
            }
          })
        Button(this.showVideo ? '收起讲解视频' : '讲解视频')
          .type(ButtonType.Capsule)
          .fontSize(12)
          .fontColor(Theme.ACCENT_PURPLE)
          .backgroundColor(Theme.GLASS_STRONG)
          .border({ width: 1, color: Theme.GLASS_BORDER })
          .margin({ right: 6, bottom: 6 })
          .onClick((): void => { this.showVideo = !this.showVideo; })
        Button(this.reflectBusy ? 'AI 复核中…' : 'AI 深度复核')
          .type(ButtonType.Capsule)
          .fontSize(12)
          .fontColor('#FFFFFF')
          .backgroundColor(this.reflectBusy ? Theme.TEXT_TERTIARY : Theme.ACCENT_PURPLE)
          .shadow({ radius: 14, color: Theme.SHADOW_STRONG, offsetY: 5 })
          .margin({ right: 6, bottom: 6 })
          .enabled(!this.reflectBusy)
          .onClick((): void => { this.runReflect(); })
      }
      .width('100%')

      // AI 深度复核结果卡片（Reflexion：多轮 critique + 最终修订稿）
      if (this.reflectBusy || this.reflectError.length > 0 ||
        (this.reflectResult !== null && this.reflectResult.llm)) {
        Column({ space: 9 }) {
          Row({ space: 8 }) {
            Text('AI 深度复核')
              .fontSize(13)
              .fontWeight(FontWeight.Medium)
              .fontColor(Theme.TEXT_PRIMARY)
            Text('Reflexion · 多轮审查')
              .fontSize(9)
              .fontColor(Theme.ACCENT_PURPLE)
              .padding({ left: 7, right: 7, top: 3, bottom: 3 })
              .backgroundColor(Theme.HALO_PURPLE)
              .borderRadius(8)
            Blank()
            if (!this.reflectBusy && this.reflectResult !== null && this.reflectResult.llm &&
              this.reflectResult.final.length > 0) {
              Text('复制结果')
                .fontSize(11)
                .fontColor(Theme.QUANTUM_BLUE)
                .padding({ left: 10, right: 10, top: 5, bottom: 5 })
                .backgroundColor(Theme.GLASS_STRONG)
                .borderRadius(9)
                .onClick((): void => { this.copyReflect(); })
            }
          }
          .width('100%')

          if (this.reflectBusy) {
            Row({ space: 8 }) {
              LoadingProgress()
                .width(18)
                .height(18)
                .color(Theme.ACCENT_PURPLE)
              Text('正在对当前纪要做多轮审核与修订，请稍候…')
                .fontSize(12)
                .fontColor(Theme.TEXT_SECONDARY)
                .layoutWeight(1)
            }
            .width('100%')
          }

          if (this.reflectError.length > 0) {
            Text(this.reflectError)
              .fontSize(12)
              .fontColor(this.reflectResult !== null && !this.reflectResult.llm ? Theme.WARNING : Theme.ERROR)
              .width('100%')
              .lineHeight(18)
          }

          if (!this.reflectBusy && this.reflectResult !== null && this.reflectResult.llm) {
            if (this.reflectResult.final.length > 0) {
              Column({ space: 5 }) {
                Text('最终修订稿')
                  .fontSize(12)
                  .fontWeight(FontWeight.Medium)
                  .fontColor(Theme.ACCENT_PURPLE)
                Text(this.reflectResult.final)
                  .fontSize(12)
                  .fontColor(Theme.TEXT_PRIMARY)
                  .lineHeight(19)
                  .width('100%')
                  .copyOption(CopyOptions.LocalDevice)
              }
              .alignItems(HorizontalAlign.Start)
              .padding(10)
              .width('100%')
              .backgroundColor(Theme.GLASS_STRONG)
              .borderRadius(12)
              .border({ width: 1, color: Theme.GLASS_BORDER })
            } else {
              Text('后端未返回最终修订文本')
                .fontSize(12)
                .fontColor(Theme.WARNING)
                .width('100%')
            }

            if (this.reflectResult.reflections.length > 0) {
              Text(`各轮评审意见（${this.reflectResult.reflections.length} 轮，点击展开/收起）`)
                .fontSize(11)
                .fontColor(Theme.TEXT_SECONDARY)
                .width('100%')
              ForEach(this.reflectResult.reflections, (r: AgentReflectIteration, ri: number) => {
                Column({ space: 6 }) {
                  Row({ space: 6 }) {
                    Text(`第 ${r.iter} 轮`)
                      .fontSize(11)
                      .fontWeight(FontWeight.Medium)
                      .fontColor(Theme.QUANTUM_BLUE)
                      .padding({ left: 7, right: 7, top: 3, bottom: 3 })
                      .backgroundColor(Theme.HALO_BLUE)
                      .borderRadius(8)
                    Text(this.reflectExpanded === ri
                      ? '评审意见'
                      : this.reflectPreview(this.reflectCritiqueOf(r)))
                      .fontSize(11)
                      .fontColor(Theme.TEXT_SECONDARY)
                      .layoutWeight(1)
                      .maxLines(1)
                      .textOverflow({ overflow: TextOverflow.Ellipsis })
                    Text(this.reflectExpanded === ri ? '收起' : '展开')
                      .fontSize(10)
                      .fontColor(Theme.QUANTUM_BLUE)
                  }
                  .width('100%')
                  .onClick((): void => {
                    this.reflectExpanded = this.reflectExpanded === ri ? -1 : ri;
                  })

                  if (this.reflectExpanded === ri) {
                    Text(this.reflectCritiqueOf(r))
                      .fontSize(12)
                      .fontColor(Theme.TEXT_PRIMARY)
                      .lineHeight(18)
                      .width('100%')
                      .copyOption(CopyOptions.LocalDevice)
                    if (r.revised.length > 0) {
                      Column({ space: 4 }) {
                        Text(`第 ${r.iter} 轮修订稿`)
                          .fontSize(11)
                          .fontWeight(FontWeight.Medium)
                          .fontColor(Theme.ACCENT_PURPLE)
                        Text(r.revised)
                          .fontSize(12)
                          .fontColor(Theme.TEXT_SECONDARY)
                          .lineHeight(18)
                          .width('100%')
                          .copyOption(CopyOptions.LocalDevice)
                      }
                      .alignItems(HorizontalAlign.Start)
                      .padding(9)
                      .width('100%')
                      .backgroundColor(Theme.GLASS_STRONG)
                      .borderRadius(10)
                      .border({ width: 1, color: Theme.GLASS_BORDER })
                    }
                  }
                }
                .padding(9)
                .width('100%')
                .backgroundColor(Theme.GLASS_CARD)
                .borderRadius(12)
                .border({ width: 1, color: Theme.GLASS_BORDER })
              }, (r: AgentReflectIteration, ri: number): string => `${ri}_${r.iter}`)
            }
            Text('复核结果为 AI 审核意见，不会自动改写正式纪要；请复制或对照后人工确认采纳。')
              .fontSize(10)
              .fontColor(Theme.TEXT_TERTIARY)
              .width('100%')
              .lineHeight(15)
          }
        }
        .padding(12)
        .width('100%')
        .backgroundColor(Theme.GLASS_CARD)
        .backgroundBlurStyle(BlurStyle.Thin)
        .borderRadius(16)
        .border({ width: 1, color: Theme.GLASS_BORDER })
        .shadow({ radius: 16, color: Theme.SHADOW, offsetY: 6 })
      }

      if (this.showVideo) {
        Column() {
          VideoPage()
        }
        .width('100%')
        .height(420)
        .backgroundColor(Theme.GLASS_CARD)
        .borderRadius(20)
        .border({ width: 1, color: Theme.GLASS_BORDER })
        .clip(true)
      }

      Row({ space: 8 }) {
        Button(this.showHistory ? '收起历史' : '历史会议')
          .type(ButtonType.Capsule)
          .fontSize(12)
          .fontColor(Theme.TEXT_PRIMARY)
          .backgroundColor(Theme.GLASS_STRONG)
          .border({ width: 1, color: Theme.GLASS_BORDER })
          .onClick((): void => { this.toggleHistory(); })
        Blank()
      }
      .width('100%')

      if (this.showHistory) {
        Column({ space: 8 }) {
          Row({ space: 8 }) {
            Text('历史会议')
              .fontSize(13).fontWeight(FontWeight.Medium).fontColor(Theme.TEXT_PRIMARY)
            Blank()
            Text(this.mergeMode ? '退出合并' : '合并多场')
              .fontSize(11)
              .fontColor(this.mergeMode ? Theme.ERROR : Theme.QUANTUM_BLUE)
              .padding({ left: 10, right: 10, top: 5, bottom: 5 })
              .backgroundColor(Theme.GLASS_STRONG).borderRadius(9)
              .onClick((): void => { this.mergeMode = !this.mergeMode; this.selectedIds = []; })
            if (this.mergeMode) {
              Text(`合并所选(${this.selectedIds.length})`)
                .fontSize(11).fontColor('#FFFFFF')
                .padding({ left: 10, right: 10, top: 5, bottom: 5 })
                .backgroundColor(Theme.QUANTUM_BLUE).borderRadius(9)
                .onClick((): void => { this.mergeSelected(); })
            }
          }
          .width('100%')

          if (this.history.length === 0) {
            Text('还没有历史会议存档（会议结束并生成纪要后会自动保存）')
              .fontSize(12)
              .fontColor(Theme.TEXT_SECONDARY)
          }
          List({ space: 6 }) {
            LazyForEach(this.historyDS, (m: MeetingMeta) => {
              ListItem() {
                Row({ space: 8 }) {
                  if (this.mergeMode) {
                    Text(this.selectedIds.indexOf(m.id) >= 0 ? '◉' : '◯')
                      .fontSize(16)
                      .fontColor(this.selectedIds.indexOf(m.id) >= 0 ? Theme.QUANTUM_BLUE : Theme.TEXT_TERTIARY)
                  }
                  Column({ space: 2 }) {
                    Text(m.title)
                      .fontSize(13)
                      .fontColor(Theme.TEXT_PRIMARY)
                      .maxLines(1)
                      .textOverflow({ overflow: TextOverflow.Ellipsis })
                    Text(this.fmtTime(m.createdAt))
                      .fontSize(10)
                      .fontColor(Theme.TEXT_TERTIARY)
                  }
                  .alignItems(HorizontalAlign.Start)
                  .layoutWeight(1)

                  if (!this.mergeMode) {
                    Text('打开')
                      .fontSize(11)
                      .fontColor(Theme.QUANTUM_BLUE)
                      .padding({ left: 10, right: 10, top: 5, bottom: 5 })
                      .backgroundColor(Theme.GLASS_STRONG)
                      .borderRadius(9)
                      .onClick((): void => { this.openHistory(m); })
                    if (this.historyDeleteId === m.id) {
                      Text('确认删除')
                        .fontSize(11)
                        .fontColor(Theme.ERROR)
                        .padding({ left: 10, right: 10, top: 5, bottom: 5 })
                        .backgroundColor('rgba(239,68,68,0.12)')
                        .borderRadius(9)
                        .onClick((): void => {
                          this.historyDeleteId = '';
                          this.removeHistory(m);
                        })
                      Text('取消')
                        .fontSize(11)
                        .fontColor(Theme.TEXT_SECONDARY)
                        .padding({ left: 8, right: 8, top: 5, bottom: 5 })
                        .onClick((): void => { this.historyDeleteId = ''; })
                    } else {
                      Text('删除')
                        .fontSize(11)
                        .fontColor(Theme.ERROR)
                        .padding({ left: 10, right: 10, top: 5, bottom: 5 })
                        .backgroundColor('rgba(239,68,68,0.08)')
                        .borderRadius(9)
                        .onClick((): void => { this.historyDeleteId = m.id; })
                    }
                  }
                }
                .width('100%')
                .padding({ top: 4, bottom: 4 })
                .onClick((): void => {
                  if (this.mergeMode) {
                    this.toggleSelect(m.id);
                  }
                })
              }
            }, (m: MeetingMeta): string => m.id)
          }
          .width('100%')
          .height(200)
          .scrollBar(BarState.Auto)
        }
        .padding(12)
        .width('100%')
        .backgroundColor(Theme.GLASS_CARD)
        .borderRadius(16)
        .border({ width: 1, color: Theme.GLASS_BORDER })
      }

      Scroll() {
        Column({ space: 12 }) {
          Row({ space: 10 }) {
            this.StatCard('时长', this.durationText)
            this.StatCard('发言', `${this.utteranceCount} 段`)
            this.StatCard('议题', `${this.topicCount} 个`)
            this.StatCard('待办', `${this.actionCount} 项`)
          }
          .width('100%')

          QcAlertPanel()

          if (this.gapAnalysis.length > 0 || this.remindersScheduled > 0) {
            Column({ space: 8 }) {
              Row() {
                Text('流程体检 · 待补缺口')
                  .fontSize(13)
                  .fontWeight(FontWeight.Medium)
                  .fontColor(Theme.TEXT_PRIMARY)
                Blank()
                if (this.remindersScheduled > 0) {
                  Text(`已设 ${this.remindersScheduled} 条提醒`)
                    .fontSize(10)
                    .fontColor(Theme.SUCCESS)
                }
              }
              .width('100%')
              ForEach(this.gapAnalysis, (g: string, gi: number) => {
                Row({ space: 8 }) {
                  Circle().width(6).height(6).fill(Theme.WARNING)
                  Text(g)
                    .fontSize(12)
                    .fontColor(Theme.TEXT_SECONDARY)
                    .layoutWeight(1)
                    .lineHeight(18)
                }
                .width('100%')
                .alignItems(VerticalAlign.Top)
              }, (g: string, gi: number) => `${gi}_${g}`)
              if (this.gapAnalysis.length === 0) {
                Text('未发现结构性缺口，可直接导出。')
                  .fontSize(12)
                  .fontColor(Theme.SUCCESS)
              }
            }
            .padding(14)
            .width('100%')
            .backgroundColor(Theme.GLASS_CARD)
            .borderRadius(16)
            .border({ width: 1, color: Theme.GLASS_BORDER })
          }

          if (this.summaries.length > 0) {
            Column({ space: 10 }) {
              Row() {
                Text('实时要点')
                  .fontSize(13)
                  .fontWeight(FontWeight.Medium)
                  .fontColor(Theme.TEXT_PRIMARY)
                Blank()
                Row({ space: 5 }) {
                  Circle().width(6).height(6).fill(Theme.SUCCESS)
                  Text('随发言更新')
                    .fontSize(10)
                    .fontColor(Theme.TEXT_SECONDARY)
                }
              }
              .width('100%')

              ForEach(this.summaries, (s: ChunkSummary) => {
                this.LiveCard(s)
              }, (s: ChunkSummary) => s.chunkId)
            }
            .padding(14)
            .width('100%')
            .backgroundColor(Theme.GLASS_CARD)
            .backgroundBlurStyle(BlurStyle.Thin)
            .borderRadius(20)
            .border({ width: 1, color: Theme.GLASS_HIGHLIGHT })
            .shadow({ radius: 20, color: Theme.SHADOW, offsetY: 8 })
          }

          if (this.minutes !== null || this.meetingActive()) {
            Column() {
              MinutesCard({ minutes: this.minutes })
            }
            .width('100%')
            .backgroundColor(Theme.GLASS_CARD)
            .backgroundBlurStyle(BlurStyle.Thin)
            .borderRadius(20)
            .border({ width: 1, color: Theme.GLASS_HIGHLIGHT })
            .shadow({ radius: 20, color: Theme.SHADOW, offsetY: 8 })
          } else {
            Column({ space: 8 }) {
              Text('暂无会议纪要')
                .fontSize(16)
                .fontWeight(FontWeight.Medium)
                .fontColor(Theme.TEXT_PRIMARY)
              Text('在「会议」页点击开始会议，纪要与待办会在会中实时生成；也可打开上方「历史会议」查看已保存的纪要。')
                .fontSize(12)
                .fontColor(Theme.TEXT_SECONDARY)
                .lineHeight(18)
                .textAlign(TextAlign.Center)
            }
            .padding({ left: 20, right: 20, top: 26, bottom: 26 })
            .width('100%')
            .backgroundColor(Theme.GLASS_CARD)
            .backgroundBlurStyle(BlurStyle.Thin)
            .borderRadius(20)
            .border({ width: 1, color: Theme.GLASS_HIGHLIGHT })
            .shadow({ radius: 20, color: Theme.SHADOW, offsetY: 8 })
          }

          if (this.exportFiles.length > 0) {
            Column({ space: 8 }) {
              Text('已生成文件（点击打开）')
                .fontSize(12)
                .fontColor(Theme.TEXT_SECONDARY)
              ForEach(this.exportFiles, (f: string, fi: number) => {
                Row() {
                  Text(this.fileName(f))
                    .fontSize(12)
                    .fontColor(Theme.TEXT_PRIMARY)
                    .layoutWeight(1)
                    .maxLines(1)
                    .textOverflow({ overflow: TextOverflow.Ellipsis })
                  Text('打开')
                    .fontSize(11)
                    .fontColor(Theme.QUANTUM_BLUE)
                }
                .padding({ left: 10, right: 10, top: 8, bottom: 8 })
                .width('100%')
                .backgroundColor(Theme.GLASS_CARD)
                .borderRadius(12)
                .border({ width: 1, color: Theme.GLASS_BORDER })
                .onClick((): void => { this.openFile(f); })
              }, (f: string, fi: number) => `${fi}_${f}`)
            }
            .width('100%')
            .padding(12)
            .backgroundColor(Theme.GLASS_CARD)
            .borderRadius(16)
            .border({ width: 1, color: Theme.GLASS_BORDER })
          }

          if (this.markdown.length > 0) {
            Column({ space: 6 }) {
              Text('Markdown 预览')
                .fontSize(12)
                .fontColor(Theme.TEXT_SECONDARY)
              Text(this.markdown)
                .fontSize(12)
                .fontColor(Theme.TEXT_SECONDARY)
                .lineHeight(18)
            }
            .width('100%')
            .padding(12)
            .backgroundColor(Theme.GLASS_CARD)
            .borderRadius(16)
            .border({ width: 1, color: Theme.GLASS_BORDER })
          }
        }
        .width('100%')
      }
      .layoutWeight(1)
      .width('100%')
    }
    .padding(14)
    .width('100%')
    .height('100%')
    .backgroundColor(Theme.BG_DEEP)
    .opacity(this.appeared ? 1 : 0)
    .translate({ y: this.appeared ? 0 : 12 })
    .animation({ duration: 380, curve: Curve.EaseOut })
  }

  @Builder
  StatCard(label: string, value: string) {
    Column({ space: 3 }) {
      Text(value)
        .fontSize(16)
        .fontWeight(FontWeight.Bold)
        .fontColor(Theme.TEXT_PRIMARY)
      Text(label)
        .fontSize(10)
        .fontColor(Theme.TEXT_TERTIARY)
    }
    .layoutWeight(1)
    .padding({ top: 10, bottom: 10 })
    .backgroundColor(Theme.GLASS_CARD)
    .borderRadius(14)
    .border({ width: 1, color: Theme.GLASS_HIGHLIGHT })
  }

  @Builder
  LiveCard(s: ChunkSummary) {
    Column({ space: 6 }) {
      Row() {
        Text(s.topic.length > 0 ? s.topic : '讨论')
          .fontSize(13)
          .fontWeight(FontWeight.Medium)
          .fontColor(Theme.QUANTUM_BLUE)
          .layoutWeight(1)
          .maxLines(1)
          .textOverflow({ overflow: TextOverflow.Ellipsis })
        Text(`${s.keyPoints.length} 要点`)
          .fontSize(10)
          .fontColor(Theme.TEXT_TERTIARY)
      }
      .width('100%')

      ForEach(s.keyPoints.slice(0, 4), (p: string, idx: number) => {
        Text(`• ${p}`)
          .fontSize(12)
          .fontColor(Theme.TEXT_SECONDARY)
          .lineHeight(18)
          .width('100%')
          .maxLines(2)
          .textOverflow({ overflow: TextOverflow.Ellipsis })
      }, (p: string, idx: number) => `${idx}_${p}`)

      if (s.decisions.length > 0) {
        Text(`决议 · ${s.decisions[0]}`)
          .fontSize(11)
          .fontColor(Theme.ACCENT_PURPLE)
          .padding({ left: 8, right: 8, top: 4, bottom: 4 })
          .backgroundColor(Theme.HALO_PURPLE)
          .borderRadius(8)
          .width('100%')
          .maxLines(1)
          .textOverflow({ overflow: TextOverflow.Ellipsis })
      }
    }
    .padding(11)
    .width('100%')
    .backgroundColor(Theme.GLASS_STRONG)
    .borderRadius(14)
    .border({ width: 1, color: Theme.GLASS_BORDER })
    .transition(TransitionEffect.OPACITY.combine(TransitionEffect.translate({ y: 10 })))
  }
}
