// 自动导出 Agent：总结生成后，后台生成 DOCX/PPTX 并记录路径。
// PDF 改为在纪要页由用户点击「PDF」显式导出（避免会议结束时突然弹出系统文件保存框打断流程）。
import { AgentMessage } from '../data/Models';
import { AgentBase } from '../agents/AgentBase';
import { meetingContext } from '../agents/MeetingContext';
import { eventBus, Topics } from '../common/EventBus';
import { SummaryExporter } from './SummaryExporter';

export class SummaryExportAgent extends AgentBase {
  readonly id: string = 'export';
  readonly name: string = '文档导出Agent';

  async handle(msg: AgentMessage): Promise<void> {
    if (msg.type !== Topics.FINAL_SUMMARY_READY) {
      return;
    }
    const files: string[] = [];
    try {
      files.push(await SummaryExporter.exportDocx());
    } catch (e) {
      console.error(`[Export] docx: ${JSON.stringify(e)}`);
    }
    try {
      files.push(await SummaryExporter.exportPptx());
    } catch (e) {
      console.error(`[Export] pptx: ${JSON.stringify(e)}`);
    }
    meetingContext.exportFiles = files;
    eventBus.emit(Topics.SUMMARY_EXPORT_READY, { count: files.length });
  }
}
