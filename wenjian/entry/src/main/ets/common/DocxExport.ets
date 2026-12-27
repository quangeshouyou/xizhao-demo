// DOCX 导出：自研最小 ZIP（stored）+ OOXML，生成 Word 可直接打开的 .docx。
// 不依赖第三方库，全部端侧完成。
import { util } from '@kit.ArkTS';
import { MeetingMinutes, TopicSection, DecisionItem, ActionItemDraft } from '../data/Models';
import { qcEngine } from '../qc/QcEngine';

interface ZipEntry {
  name: string;
  data: Uint8Array;
  crc: number;
  offset: number;
}

export class DocxExport {
  private static TABLE: number[] = [];

  private static crcTable(): number[] {
    if (DocxExport.TABLE.length === 0) {
      for (let n: number = 0; n < 256; n++) {
        let c: number = n;
        for (let k: number = 0; k < 8; k++) {
          c = (c & 1) !== 0 ? (0xEDB88320 ^ (c >>> 1)) : (c >>> 1);
        }
        DocxExport.TABLE.push(c >>> 0);
      }
    }
    return DocxExport.TABLE;
  }

  private static crc32(data: Uint8Array): number {
    const table: number[] = DocxExport.crcTable();
    let c: number = 0xFFFFFFFF;
    for (let i: number = 0; i < data.length; i++) {
      c = table[(c ^ data[i]) & 0xFF] ^ (c >>> 8);
    }
    return (c ^ 0xFFFFFFFF) >>> 0;
  }

  private static pushU16(arr: number[], v: number): void {
    arr.push(v & 0xFF, (v >>> 8) & 0xFF);
  }

  private static pushU32(arr: number[], v: number): void {
    arr.push(v & 0xFF, (v >>> 8) & 0xFF, (v >>> 16) & 0xFF, (v >>> 24) & 0xFF);
  }

  private static utf8(s: string): Uint8Array {
    return new util.TextEncoder().encodeInto(s);
  }

  private static esc(s: string): string {
    return s.replace(/&/g, '&amp;').replace(/</g, '&lt;').replace(/>/g, '&gt;')
      .replace(/"/g, '&quot;').replace(/'/g, '&apos;');
  }

  private static para(text: string, bold: boolean): string {
    const rpr: string = bold
      ? '<w:rPr><w:b/><w:sz w:val="30"/><w:szCs w:val="30"/></w:rPr>'
      : '<w:rPr><w:sz w:val="22"/><w:szCs w:val="22"/></w:rPr>';
    return `<w:p><w:r>${rpr}<w:t xml:space="preserve">${DocxExport.esc(text)}</w:t></w:r></w:p>`;
  }

  private static documentXml(m: MeetingMinutes): string {
    const body: string[] = [];
    body.push(DocxExport.para('会议纪要', true));
    body.push(DocxExport.para(`生成时间：${new Date(m.generatedAt).toLocaleString()} ｜ 来源：${m.source} ｜ 版本：v${m.version}`, false));
    body.push(DocxExport.para('', false));
    body.push(DocxExport.para('一、会议概要', true));
    body.push(DocxExport.para(m.overview.length > 0 ? m.overview : '（暂无概要）', false));
    body.push(DocxExport.para('', false));
    body.push(DocxExport.para('二、议题', true));
    if (m.topics.length === 0) {
      body.push(DocxExport.para('（暂无议题）', false));
    }
    for (let i: number = 0; i < m.topics.length; i++) {
      const t: TopicSection = m.topics[i];
      body.push(DocxExport.para(`${i + 1}. ${t.title}`, false));
      for (const p of t.keyPoints) {
        body.push(DocxExport.para(`   • ${p}`, false));
      }
    }
    body.push(DocxExport.para('', false));
    body.push(DocxExport.para('三、决议事项', true));
    if (m.decisions.length === 0) {
      body.push(DocxExport.para('（暂无决议）', false));
    }
    for (const d of m.decisions) {
      body.push(DocxExport.para(`• ${d.text}`, false));
    }
    body.push(DocxExport.para('', false));
    body.push(DocxExport.para('四、待办事项', true));
    if (m.actionItems.length === 0) {
      body.push(DocxExport.para('（暂无待办）', false));
    }
    for (const a of m.actionItems) {
      const owner: string = a.ownerName.length > 0 ? a.ownerName : '待确认';
      const due: string = a.dueText.length > 0 ? a.dueText : '时间待定';
      body.push(DocxExport.para(`• [ ] ${owner}：${a.description}（${due}）`, false));
    }
    body.push(DocxExport.para('', false));
    body.push(DocxExport.para('五、质控审查提示', true));
    const qcLines: string[] = qcEngine.formatPlainLines().split('\n');
    for (const line of qcLines) {
      body.push(DocxExport.para(line, false));
    }
    return '<?xml version="1.0" encoding="UTF-8" standalone="yes"?>' +
      '<w:document xmlns:w="http://schemas.openxmlformats.org/wordprocessingml/2006/main">' +
      '<w:body>' + body.join('') +
      '<w:sectPr><w:pgSz w:w="11906" w:h="16838"/><w:pgMar w:top="1440" w:right="1440" w:bottom="1440" w:left="1440"/></w:sectPr>' +
      '</w:body></w:document>';
  }

  private static contentTypes(): string {
    return '<?xml version="1.0" encoding="UTF-8" standalone="yes"?>' +
      '<Types xmlns="http://schemas.openxmlformats.org/package/2006/content-types">' +
      '<Default Extension="rels" ContentType="application/vnd.openxmlformats-package.relationships+xml"/>' +
      '<Default Extension="xml" ContentType="application/xml"/>' +
      '<Override PartName="/word/document.xml" ContentType="application/vnd.openxmlformats-officedocument.wordprocessingml.document.main+xml"/>' +
      '</Types>';
  }

  private static rels(): string {
    return '<?xml version="1.0" encoding="UTF-8" standalone="yes"?>' +
      '<Relationships xmlns="http://schemas.openxmlformats.org/package/2006/relationships">' +
      '<Relationship Id="rId1" Type="http://schemas.openxmlformats.org/officeDocument/2006/relationships/officeDocument" Target="word/document.xml"/>' +
      '</Relationships>';
  }

  private static zip(files: ZipEntry[]): Uint8Array {
    const out: number[] = [];
    for (const f of files) {
      f.offset = out.length;
      DocxExport.pushU32(out, 0x04034B50);
      DocxExport.pushU16(out, 20);
      DocxExport.pushU16(out, 0);
      DocxExport.pushU16(out, 0);
      DocxExport.pushU16(out, 0);
      DocxExport.pushU16(out, 0);
      DocxExport.pushU32(out, f.crc);
      DocxExport.pushU32(out, f.data.length);
      DocxExport.pushU32(out, f.data.length);
      const name: Uint8Array = DocxExport.utf8(f.name);
      DocxExport.pushU16(out, name.length);
      DocxExport.pushU16(out, 0);
      for (let i: number = 0; i < name.length; i++) {
        out.push(name[i]);
      }
      for (let i: number = 0; i < f.data.length; i++) {
        out.push(f.data[i]);
      }
    }
    const cdStart: number = out.length;
    for (const f of files) {
      DocxExport.pushU32(out, 0x02014B50);
      DocxExport.pushU16(out, 20);
      DocxExport.pushU16(out, 20);
      DocxExport.pushU16(out, 0);
      DocxExport.pushU16(out, 0);
      DocxExport.pushU16(out, 0);
      DocxExport.pushU16(out, 0);
      DocxExport.pushU32(out, f.crc);
      DocxExport.pushU32(out, f.data.length);
      DocxExport.pushU32(out, f.data.length);
      const name: Uint8Array = DocxExport.utf8(f.name);
      DocxExport.pushU16(out, name.length);
      DocxExport.pushU16(out, 0);
      DocxExport.pushU16(out, 0);
      DocxExport.pushU16(out, 0);
      DocxExport.pushU16(out, 0);
      DocxExport.pushU32(out, 0);
      DocxExport.pushU32(out, f.offset);
      for (let i: number = 0; i < name.length; i++) {
        out.push(name[i]);
      }
    }
    const cdSize: number = out.length - cdStart;
    DocxExport.pushU32(out, 0x06054B50);
    DocxExport.pushU16(out, 0);
    DocxExport.pushU16(out, 0);
    DocxExport.pushU16(out, files.length);
    DocxExport.pushU16(out, files.length);
    DocxExport.pushU32(out, cdSize);
    DocxExport.pushU32(out, cdStart);
    DocxExport.pushU16(out, 0);
    return new Uint8Array(out);
  }

  static build(m: MeetingMinutes): Uint8Array {
    const files: ZipEntry[] = [];
    const add = (name: string, text: string): void => {
      const data: Uint8Array = DocxExport.utf8(text);
      files.push({ name: name, data: data, crc: DocxExport.crc32(data), offset: 0 });
    };
    add('[Content_Types].xml', DocxExport.contentTypes());
    add('_rels/.rels', DocxExport.rels());
    add('word/document.xml', DocxExport.documentXml(m));
    return DocxExport.zip(files);
  }
}
