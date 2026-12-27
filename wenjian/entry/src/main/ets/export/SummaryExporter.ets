// 会议总结导出：内置 OOXML 模板 → 解压 → 替换占位符 → 重新打包为 DOCX/PPTX。
import { fileIo } from '@kit.CoreFileKit';
import { zlib } from '@kit.BasicServicesKit';
import { common } from '@kit.AbilityKit';
import { meetingContext } from '../agents/MeetingContext';
import { FileUtil } from '../common/FileUtil';
import { ZipWriter } from './ZipWriter';
import { qcEngine } from '../qc/QcEngine';

export class SummaryExporter {
  private static readonly DOCX_ENTRIES: string[] = [
    '[Content_Types].xml', '_rels/.rels', 'docProps/core.xml', 'docProps/app.xml',
    'word/document.xml', 'word/_rels/document.xml.rels', 'word/styles.xml',
    'word/stylesWithEffects.xml', 'word/settings.xml', 'word/webSettings.xml',
    'word/fontTable.xml', 'word/theme/theme1.xml', 'customXml/item1.xml',
    'customXml/_rels/item1.xml.rels', 'customXml/itemProps1.xml',
    'word/numbering.xml', 'docProps/thumbnail.jpeg'
  ];
  private static readonly PPTX_ENTRIES: string[] = [
    '[Content_Types].xml', '_rels/.rels', 'docProps/core.xml', 'docProps/app.xml',
    'ppt/presentation.xml', 'ppt/_rels/presentation.xml.rels', 'ppt/presProps.xml',
    'ppt/viewProps.xml', 'ppt/theme/theme1.xml', 'ppt/tableStyles.xml',
    'ppt/slideMasters/slideMaster1.xml', 'ppt/slideMasters/_rels/slideMaster1.xml.rels',
    'ppt/slideLayouts/slideLayout11.xml', 'ppt/slideLayouts/_rels/slideLayout11.xml.rels',
    'ppt/slideLayouts/slideLayout1.xml', 'ppt/slideLayouts/_rels/slideLayout1.xml.rels',
    'ppt/slideLayouts/slideLayout2.xml', 'ppt/slideLayouts/_rels/slideLayout2.xml.rels',
    'ppt/slideLayouts/slideLayout3.xml', 'ppt/slideLayouts/_rels/slideLayout3.xml.rels',
    'ppt/slideLayouts/slideLayout4.xml', 'ppt/slideLayouts/_rels/slideLayout4.xml.rels',
    'ppt/slideLayouts/slideLayout5.xml', 'ppt/slideLayouts/_rels/slideLayout5.xml.rels',
    'ppt/slideLayouts/slideLayout6.xml', 'ppt/slideLayouts/_rels/slideLayout6.xml.rels',
    'ppt/slideLayouts/slideLayout7.xml', 'ppt/slideLayouts/_rels/slideLayout7.xml.rels',
    'ppt/slideLayouts/slideLayout8.xml', 'ppt/slideLayouts/_rels/slideLayout8.xml.rels',
    'ppt/slideLayouts/slideLayout9.xml', 'ppt/slideLayouts/_rels/slideLayout9.xml.rels',
    'ppt/slideLayouts/slideLayout10.xml', 'ppt/slideLayouts/_rels/slideLayout10.xml.rels',
    'ppt/printerSettings/printerSettings1.bin',
    'ppt/slides/slide1.xml', 'ppt/slides/_rels/slide1.xml.rels',
    'ppt/slides/slide2.xml', 'ppt/slides/_rels/slide2.xml.rels',
    'ppt/slides/slide3.xml', 'ppt/slides/_rels/slide3.xml.rels',
    'docProps/thumbnail.jpeg'
  ];


  private static esc(s: string): string {
    return s.replace(/&/g, '&amp;').replace(/</g, '&lt;').replace(/>/g, '&gt;');
  }

  private static dateText(): string {
    const d: Date = new Date();
    return `${d.getFullYear()}-${(d.getMonth() + 1).toString().padStart(2, '0')}-${d.getDate().toString().padStart(2, '0')} ${d.getHours().toString().padStart(2, '0')}:${d.getMinutes().toString().padStart(2, '0')}`;
  }

  private static summaryText(): string {
    return meetingContext.finalSummary.length > 0
      ? meetingContext.finalSummary
      : (meetingContext.minutes?.overview ?? '暂无总结');
  }

  private static qcText(): string {
    return qcEngine.formatPlainLines();
  }

  private static decisionsText(): string {
    const m = meetingContext.minutes;
    if (m === null || m.decisions.length === 0) {
      return '未形成明确决议。';
    }
    return m.decisions.map((d) => `• ${d.text}`).join('\n');
  }

  private static actionsText(): string {
    // 最终纪要生成后以纪要里的待办为准（LLM 重新整理过），否则使用实时待办
    const m = meetingContext.minutes;
    const items = (m !== null && m.actionItems.length > 0) ? m.actionItems : meetingContext.actionItems;
    if (items.length === 0) {
      return '暂无待办。';
    }
    return items.map((a) => `• ${a.description}（${a.ownerName.length > 0 ? a.ownerName : '待确认'}，${a.dueText.length > 0 ? a.dueText : '时间待定'}）`).join('\n');
  }

  private static materialsText(): string {
    const out: string[] = [];
    for (const k of meetingContext.knowledge.slice(-8)) {
      out.push(`• [${k.type}/${k.source}] ${k.content.substring(0, 200)}`);
    }
    for (const n of meetingContext.graphNodes.slice(0, 12)) {
      out.push(`• 思维图：${n.label}`);
    }
    return out.length > 0 ? out.join('\n') : '暂无资料。';
  }

  /** 递归删除导出临时目录/文件，避免沙箱中残留 tpl_* 与 export_* 垃圾 */
  private static removePath(path: string): void {
    try {
      if (!FileUtil.exists(path)) {
        return;
      }
      let isDir: boolean = false;
      try {
        isDir = fileIo.statSync(path).isDirectory();
      } catch (e) {
        isDir = false;
      }
      if (!isDir) {
        fileIo.unlinkSync(path);
        return;
      }
      const names: string[] = fileIo.listFileSync(path);
      for (const name of names) {
        SummaryExporter.removePath(`${path}/${name}`);
      }
      fileIo.rmdirSync(path);
    } catch (e) {
      console.warn(`[Unpack] cleanup failed: ${JSON.stringify(e)}`);
    }
  }

  private static async unpack(templateName: string, workDir: string): Promise<void> {
    console.info(`[Unpack] enter ${templateName}`);
    const ctx: common.UIAbilityContext = getContext() as common.UIAbilityContext;
    const data: Uint8Array = ctx.resourceManager.getRawFileContentSync(templateName);
    // 模板写到 filesDir 根目录（根目录写入已稳定可用），避免往新建子目录写文件时的 ENOENT
    const dot: number = templateName.lastIndexOf('.');
    const ext: string = dot >= 0 ? templateName.substring(dot) : '';
    const templatePath: string = FileUtil.filesPath(`tpl_${Date.now()}${ext}`);
    const ab: ArrayBuffer = new ArrayBuffer(data.length);
    new Uint8Array(ab).set(data);
    FileUtil.writeBytes(templatePath, ab);
    const outDir: string = `${workDir}/out`;
    FileUtil.ensureDir(outDir);
    let isDir: boolean = false;
    try {
      isDir = fileIo.statSync(outDir).isDirectory();
    } catch (e) {
      console.error(`[Unpack] outStat err ${JSON.stringify(e)}`);
    }
    console.info(`[Unpack] tplWrote=${FileUtil.exists(templatePath)} outDir=${FileUtil.exists(outDir)} isDir=${isDir}`);
    try {
      await zlib.decompressFile(templatePath, outDir, {});
    } finally {
      // 模板压缩包解压后不再需要，立即删除临时模板文件
      SummaryExporter.removePath(templatePath);
    }
  }

  private static replaceFile(path: string, map: Map<string, string>, br: string): void {
    let s: string = FileUtil.readText(path);
    map.forEach((v: string, k: string) => {
      s = s.split(k).join(v.split('\n').join(br));
    });
    FileUtil.writeText(path, s);
  }

  private static pack(entries: string[], work: string, out: string): void {
    const zw: ZipWriter = new ZipWriter();
    for (const name of entries) {
      const p: string = `${work}/out/${name}`;
      if (!FileUtil.exists(p)) {
        console.error(`[Pptx] missing entry: ${name}`);
        continue;
      }
      const ab: ArrayBuffer = FileUtil.readBytes(p);
      zw.add(name, new Uint8Array(ab));
    }
    zw.write(out);
    console.info(`[Pptx] packed entries=${entries.length} out=${FileUtil.exists(out)}`);
  }

  static async exportDocx(): Promise<string> {
    const stamp: string = `${Date.now()}`;
    const work: string = FileUtil.filesPath(`export_docx_${stamp}`);
    FileUtil.ensureDir(work);
    try {
      await SummaryExporter.unpack('summary_template.docx', work);
      const map: Map<string, string> = new Map<string, string>();
      map.set('{{TITLE}}', SummaryExporter.esc(meetingContext.meeting?.title ?? '会议纪要'));
      map.set('{{DATE}}', SummaryExporter.dateText());
      map.set('{{SUMMARY}}', SummaryExporter.esc(SummaryExporter.summaryText() +
        '\n\n质控审查提示\n' + SummaryExporter.qcText()));
      map.set('{{DECISIONS}}', SummaryExporter.esc(SummaryExporter.decisionsText()));
      map.set('{{ACTIONS}}', SummaryExporter.esc(SummaryExporter.actionsText()));
      map.set('{{MATERIALS}}', SummaryExporter.esc(SummaryExporter.materialsText()));
      SummaryExporter.replaceFile(`${work}/out/word/document.xml`, map, '</w:t><w:br/><w:t xml:space="preserve">');
      const out: string = FileUtil.filesPath(`会议总结_${stamp}.docx`);
      SummaryExporter.pack(SummaryExporter.DOCX_ENTRIES, work, out);
      return out;
    } finally {
      // 清理解压与中间文件（最终导出的 docx 已保存到 filesDir 根目录）
      SummaryExporter.removePath(work);
    }
  }

  private static topicsBrief(): string {
    const lines: string[] = [];
    const m = meetingContext.minutes;
    if (m !== null) {
      for (const t of m.topics) {
        lines.push(`【${t.title}】${t.keyPoints.slice(0, 3).join('；')}`);
      }
    } else {
      for (const s of meetingContext.summaries) {
        lines.push(`【${s.topic}】${s.keyPoints.slice(0, 3).join('；')}`);
      }
    }
    return lines.length > 0 ? lines.join('\n') : '暂无议题。';
  }

  private static risksBrief(): string {
    const g: string[] = meetingContext.gapAnalysis;
    return g.length > 0 ? g.join('\n') : '';
  }

  /** 自绘图片页：整图 + 底部标题/说明 */
  private static pictureSlideXml(caption: string): string {
    return `<?xml version='1.0' encoding='UTF-8' standalone='yes'?>`
      + `<p:sld xmlns:a="http://schemas.openxmlformats.org/drawingml/2006/main" xmlns:p="http://schemas.openxmlformats.org/presentationml/2006/main" xmlns:r="http://schemas.openxmlformats.org/officeDocument/2006/relationships"><p:cSld><p:spTree>`
      + `<p:nvGrpSpPr><p:cNvPr id="1" name=""/><p:cNvGrpSpPr/><p:nvPr/></p:nvGrpSpPr><p:grpSpPr/>`
      + `<p:pic><p:nvPicPr><p:cNvPr id="10" name="Picture"/><p:cNvPicPr/><p:nvPr/></p:nvPicPr>`
      + `<p:blipFill><a:blip r:embed="rId2"/><a:stretch><a:fillRect/></a:stretch></p:blipFill>`
      + `<p:spPr><a:xfrm><a:off x="457200" y="260000"/><a:ext cx="11257295" cy="5300000"/></a:xfrm><a:prstGeom prst="rect"><a:avLst/></a:prstGeom></p:spPr></p:pic>`
      + `<p:sp><p:nvSpPr><p:cNvPr id="11" name="Caption"/><p:cNvSpPr txBox="1"/><p:nvPr/></p:nvSpPr>`
      + `<p:spPr><a:xfrm><a:off x="457200" y="5650000"/><a:ext cx="11257295" cy="900000"/></a:xfrm></p:spPr>`
      + `<p:txBody><a:bodyPr/><a:lstStyle/><a:p><a:r><a:rPr lang="zh-CN" sz="2000" b="1"/><a:t>${caption}</a:t></a:r></a:p></p:txBody></p:sp>`
      + `</p:spTree></p:cSld><p:clrMapOvr><a:masterClrMapping/></p:clrMapOvr></p:sld>`;
  }

  static async exportPptx(): Promise<string> {
    console.info('[Pptx] enter exportPptx');
    const stamp: string = `${Date.now()}`;
    const work: string = FileUtil.filesPath(`export_pptx_${stamp}`);
    FileUtil.ensureDir(work);
    try {
      await SummaryExporter.unpack('summary_template.pptx', work);
      console.info(`[Pptx] unpacked work=${work} out=${FileUtil.exists(`${work}/out/ppt/presentation.xml`)}`);
      // 正文更完整：总结 + 议题要点 + 风险缺口
      const risks: string = SummaryExporter.risksBrief();
      let summaryWide: string = SummaryExporter.summaryText() + '\n\n议题要点：\n' + SummaryExporter.topicsBrief();
      if (risks.length > 0) {
        summaryWide += '\n\n风险与缺口：\n' + risks;
      }
      summaryWide += '\n\n质控审查提示：\n' + SummaryExporter.qcText();
      const map: Map<string, string> = new Map<string, string>();
      map.set('{{TITLE}}', SummaryExporter.esc(meetingContext.meeting?.title ?? '会议总结'));
      map.set('{{DATE}}', SummaryExporter.dateText());
      map.set('{{SUMMARY}}', SummaryExporter.esc(summaryWide));
      map.set('{{DECISIONS}}', SummaryExporter.esc(SummaryExporter.decisionsText()));
      map.set('{{ACTIONS}}', SummaryExporter.esc(SummaryExporter.actionsText()));
      for (let i: number = 1; i <= 3; i++) {
        SummaryExporter.replaceFile(`${work}/out/ppt/slides/slide${i}.xml`, map, ' / ');
      }

      // 追加图片页（最多 3 张，直接嵌入现场截图/视频关键帧）
      const entries: string[] = SummaryExporter.PPTX_ENTRIES.slice();
      const imgs = meetingContext.mediaImages.slice(-3);
      let slideNo: number = 4;
      let relNo: number = 10;
      let mediaNo: number = 1;
      let sldIds: string = '';
      let presRels: string = '';
      let ctOverrides: string = '';
      for (const mi of imgs) {
        let bytes: ArrayBuffer = new ArrayBuffer(0);
        try {
          bytes = FileUtil.readBytes(mi.path);
        } catch (e) {
          continue;
        }
        if (bytes.byteLength < 100 || bytes.byteLength > 3 * 1024 * 1024) {
          continue;
        }
        const mediaName: string = `image${mediaNo}.jpg`;
        FileUtil.ensureDir(`${work}/out/ppt/media`);
        FileUtil.writeBytes(`${work}/out/ppt/media/${mediaName}`, bytes);
        const slideName: string = `slide${slideNo}.xml`;
        FileUtil.writeText(`${work}/out/ppt/slides/${slideName}`,
          SummaryExporter.pictureSlideXml(SummaryExporter.esc(mi.caption)));
        const relXml: string = `<?xml version='1.0' encoding='UTF-8' standalone='yes'?>`
          + `<Relationships xmlns="http://schemas.openxmlformats.org/package/2006/relationships">`
          + `<Relationship Id="rId1" Type="http://schemas.openxmlformats.org/officeDocument/2006/relationships/slideLayout" Target="../slideLayouts/slideLayout7.xml"/>`
          + `<Relationship Id="rId2" Type="http://schemas.openxmlformats.org/officeDocument/2006/relationships/image" Target="../media/${mediaName}"/>`
          + `</Relationships>`;
        FileUtil.writeText(`${work}/out/ppt/slides/_rels/${slideName}.rels`, relXml);
        entries.push(`ppt/slides/${slideName}`);
        entries.push(`ppt/slides/_rels/${slideName}.rels`);
        entries.push(`ppt/media/${mediaName}`);
        const sid: number = 258 + (slideNo - 3);
        sldIds += `<p:sldId id="${sid}" r:id="rId${relNo}"/>`;
        presRels += `<Relationship Id="rId${relNo}" Type="http://schemas.openxmlformats.org/officeDocument/2006/relationships/slide" Target="slides/${slideName}"/>`;
        ctOverrides += `<Override PartName="/ppt/slides/${slideName}" ContentType="application/vnd.openxmlformats-officedocument.presentationml.slide+xml"/>`;
        slideNo++;
        relNo++;
        mediaNo++;
      }
      console.info(`[Pptx] imageSlides=${mediaNo - 1} extraEntries=${entries.length - SummaryExporter.PPTX_ENTRIES.length}`);
      if (mediaNo > 1) {
        let pres: string = FileUtil.readText(`${work}/out/ppt/presentation.xml`);
        pres = pres.replace('</p:sldIdLst>', sldIds + '</p:sldIdLst>');
        FileUtil.writeText(`${work}/out/ppt/presentation.xml`, pres);
        let prels: string = FileUtil.readText(`${work}/out/ppt/_rels/presentation.xml.rels`);
        prels = prels.replace('</Relationships>', presRels + '</Relationships>');
        FileUtil.writeText(`${work}/out/ppt/_rels/presentation.xml.rels`, prels);
        let ct: string = FileUtil.readText(`${work}/out/[Content_Types].xml`);
        ct = ct.replace('</Types>', ctOverrides + '</Types>');
        FileUtil.writeText(`${work}/out/[Content_Types].xml`, ct);
      }
      const out: string = FileUtil.filesPath(`会议总结_${stamp}.pptx`);
      SummaryExporter.pack(entries, work, out);
      return out;
    } finally {
      // 清理解压与中间文件（最终导出的 pptx 已保存到 filesDir 根目录）
      SummaryExporter.removePath(work);
    }
  }
}
