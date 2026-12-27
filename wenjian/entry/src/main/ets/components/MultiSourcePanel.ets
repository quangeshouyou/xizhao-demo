// 多文件 / 图片 / 视频 统一导入：一次选多个，抽取文本并入纪要、思维图与导出报告。
// 图片会 OCR 并把原图纳入“现场与画面”，Word/PPT/TXT 直接抽取正文；PDF 提示转 Word。
import { picker, fileIo } from '@kit.CoreFileKit';
import { common } from '@kit.AbilityKit';
import { promptAction } from '@kit.ArkUI';
import { FileUtil } from '../common/FileUtil';
import { DocExtract } from '../common/DocExtract';
import { agentBus } from '../agents/AgentBus';
import { meetingContext } from '../agents/MeetingContext';
import { Topics } from '../common/EventBus';
import { Theme } from '../theme/Theme';
import { stepReporter } from '../common/StepReporter';

const MAX_CONTENT: number = 6000;

@Component
export struct MultiSourcePanel {
  @State private status: string = '';
  @State private running: boolean = false;
  @State private count: number = 0;
  @State private failed: number = 0;

  private async pick(): Promise<void> {
    if (this.running) {
      return;
    }
    try {
      const ctx: common.UIAbilityContext = getContext(this) as common.UIAbilityContext;
      const docPicker: picker.DocumentViewPicker = new picker.DocumentViewPicker(ctx);
      const options: picker.DocumentSelectOptions = new picker.DocumentSelectOptions();
      options.maxSelectNumber = 20;
      options.fileSuffixFilters = [
        '.docx', '.pptx', '.pdf', '.txt', '.md', '.json',
        '.jpg', '.jpeg', '.png', '.bmp',
        '.mp4', '.mov', '.mkv', '.avi', '.webm'
      ];
      const uris: string[] = await docPicker.select(options);
      if (uris.length === 0) {
        return;
      }
      this.running = true;
      this.count = 0;
      this.failed = 0;
      const ds: Record<string, Object> = {};
      ds['files'] = uris.length;
      stepReporter.step('meeting', 'multi_import_started', undefined, undefined, 'started', ds);
      for (let i: number = 0; i < uris.length; i++) {
        this.status = `处理中 ${i + 1}/${uris.length}…`;
        await this.ingestOne(uris[i]);
      }
      this.status = `完成：成功 ${this.count} 个${this.failed > 0 ? `，失败 ${this.failed} 个` : ''}；内容已并入资料/纪要/思维图，图片已纳入导出报告`;
      promptAction.showToast({ message: this.status });
      const df: Record<string, Object> = {};
      df['ok'] = this.count;
      df['failed'] = this.failed;
      stepReporter.step('meeting', 'multi_import_finished', undefined, undefined, 'finished', df);
    } catch (e) {
      this.status = `导入失败：${JSON.stringify(e)}`;
      stepReporter.step('meeting', 'multi_import_finished', undefined, undefined, 'failed');
    } finally {
      this.running = false;
    }
  }

  private async ingestOne(uri: string): Promise<void> {
    const name: string = uri.substring(uri.lastIndexOf('/') + 1);
    const ext: string = DocExtract.extOf(name);
    const dest: string = FileUtil.filesPath(`upload_${Date.now()}_${Math.floor(Math.random() * 100000)}${ext}`);
    // 媒体/文档 URI 不能直接当路径拷贝：先 open 拿 fd，再按 fd 复制到沙箱
    try {
      const src = fileIo.openSync(uri, fileIo.OpenMode.READ_ONLY);
      try {
        fileIo.copyFileSync(src.fd, dest);
      } finally {
        fileIo.closeSync(src);
      }
    } catch (e) {
      this.failed++;
      this.status = `复制失败：${name}（${JSON.stringify(e)}）`;
      console.error(`[MultiImport] copy failed ${name}: ${JSON.stringify(e)}`);
      return;
    }
    const isImg: boolean = ['.jpg', '.jpeg', '.png', '.bmp'].indexOf(ext) >= 0;
    const isVid: boolean = ['.mp4', '.mov', '.mkv', '.avi', '.webm'].indexOf(ext) >= 0;
    let text: string = '';
    let type: string = 'doc';
    if (isImg) {
      type = 'img';
      text = await DocExtract.fromImage(dest);
      // 即使没识别出文字，原图也要进入报告“现场与画面”
      meetingContext.addImage(dest, `资料图片：${name}`);
      this.count++;
      console.info(`[MultiImport] image ${name} ocrLen=${text.length}`);
      if (text.trim().length === 0) {
        this.status = `图片已加入报告（未识别到文字）：${name}`;
        return;
      }
    } else if (isVid) {
      type = 'video';
      text = `视频附件：${name}（如需逐字转写，请用“导入会议视频”）`;
    } else if (ext === '.pdf') {
      type = 'doc';
      text = `PDF 附件：${name}（端侧暂不支持直接解析，请转成 Word/文本后上传以纳入纪要）`;
    } else {
      type = 'doc';
      text = await DocExtract.fromDocument(dest);
      console.info(`[MultiImport] doc ${name} len=${text.length}`);
    }
    if (text.trim().length === 0) {
      this.failed++;
      this.status = `未提取到内容：${name}`;
      return;
    }
    const msg = agentBus.createMessage('ui', 'multimodal', Topics.UPLOAD_FILE, {
      type: type, content: text.substring(0, MAX_CONTENT), source: 'upload'
    });
    await agentBus.dispatch(msg);
    if (!isImg) {
      this.count++;
    }
  }

  build() {
    Column({ space: 8 }) {
      Row() {
        Text('多文件 / 图片 / 视频导入')
          .fontSize(13)
          .fontWeight(FontWeight.Medium)
          .fontColor(Theme.TEXT_PRIMARY)
        Blank()
      }
      .width('100%')

      Text('一次可选多个：Word / PPT / TXT / MD、图片(OCR)、视频(登记)。识别内容并入纪要、思维图；图片会作为截图进入导出的 PDF/PPT。')
        .fontSize(10)
        .fontColor(Theme.TEXT_SECONDARY)
        .lineHeight(15)

      Button(this.running ? '处理中…' : '选择文件并导入')
        .type(ButtonType.Capsule)
        .fontSize(12)
        .fontColor('#FFFFFF')
        .backgroundColor(Theme.QUANTUM_BLUE)
        .enabled(!this.running)
        .onClick((): void => { this.pick(); })

      if (this.status.length > 0) {
        Text(this.status)
          .fontSize(10)
          .fontColor(Theme.TEXT_SECONDARY)
          .width('100%')
      }
    }
    .padding(12)
    .width('100%')
    .backgroundColor(Theme.GLASS_CARD)
    .borderRadius(16)
    .border({ width: 1, color: Theme.GLASS_BORDER })
  }
}
