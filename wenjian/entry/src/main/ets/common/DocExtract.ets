// 本地文件文本抽取：TXT/MD 直读；DOCX/PPTX 解压后取 <w:t>/<a:t>；图片走端侧 OCR。
// PDF 端侧无法可靠解析（多为压缩流），由调用方提示转 Word/文本。
import { zlib } from '@kit.BasicServicesKit';
import { fileIo } from '@kit.CoreFileKit';
import { image } from '@kit.ImageKit';
import { textRecognition } from '@kit.CoreVisionKit';
import { FileUtil } from './FileUtil';

export class DocExtract {
  static extOf(path: string): string {
    const d: number = path.lastIndexOf('.');
    return d >= 0 ? path.substring(d).toLowerCase() : '';
  }

  private static decodeXml(s: string): string {
    return s.replace(/&amp;/g, '&').replace(/&lt;/g, '<').replace(/&gt;/g, '>').replace(/&quot;/g, '"').replace(/&apos;/g, '\'');
  }

  private static zipText(workDir: string, files: string[]): string {
    const out: string[] = [];
    for (const f of files) {
      const p: string = `${workDir}/${f}`;
      if (!FileUtil.exists(p)) {
        continue;
      }
      const xml: string = FileUtil.readText(p);
      const re: RegExp = /<(?:w|a):t[^>]*>([^<]*)<\/(?:w|a):t>/g;
      let m: RegExpExecArray | null = re.exec(xml);
      while (m !== null) {
        const t: string = DocExtract.decodeXml(m[1]).trim();
        if (t.length > 0) {
          out.push(t);
        }
        m = re.exec(xml);
      }
    }
    return out.join(' ');
  }

  /** 递归删除临时解压目录（失败仅记录，不影响主流程） */
  private static removeDir(dir: string): void {
    try {
      if (!FileUtil.exists(dir)) {
        return;
      }
      let isDir: boolean = false;
      try {
        isDir = fileIo.statSync(dir).isDirectory();
      } catch (e) {
        isDir = false;
      }
      if (!isDir) {
        fileIo.unlinkSync(dir);
        return;
      }
      const names: string[] = fileIo.listFileSync(dir);
      for (const name of names) {
        DocExtract.removeDir(`${dir}/${name}`);
      }
      fileIo.rmdirSync(dir);
    } catch (e) {
      console.warn(`[DocExtract] cleanup failed: ${JSON.stringify(e)}`);
    }
  }

  /** 抽取文档文本（txt/md/json/csv/docx/pptx）；其他返回空串 */
  static async fromDocument(path: string): Promise<string> {
    const ext: string = DocExtract.extOf(path);
    if (ext === '.txt' || ext === '.md' || ext === '.json' || ext === '.csv') {
      return FileUtil.readText(path);
    }
    if (ext !== '.docx' && ext !== '.pptx') {
      return '';
    }
    const work: string = FileUtil.filesPath(`extract_${Date.now()}_${Math.floor(Math.random() * 100000)}`);
    FileUtil.ensureDir(work);
    try {
      try {
        await zlib.decompressFile(path, work, {});
      } catch (e) {
        console.error(`[DocExtract] unzip failed: ${JSON.stringify(e)}`);
        return '';
      }
      if (ext === '.docx') {
        return DocExtract.zipText(work, ['word/document.xml']);
      }
      const files: string[] = [];
      for (let i: number = 1; i <= 80; i++) {
        const f: string = `ppt/slides/slide${i}.xml`;
        if (!FileUtil.exists(`${work}/${f}`)) {
          break;
        }
        files.push(f);
      }
      return DocExtract.zipText(work, files);
    } finally {
      // 解压出的临时目录用完即删，避免长期累积占用沙箱存储
      DocExtract.removeDir(work);
    }
  }

  /** 端侧 OCR 抽取图片文字 */
  static async fromImage(path: string): Promise<string> {
    let fd: number = -1;
    let src: image.ImageSource | null = null;
    let pm: image.PixelMap | null = null;
    let ocrInited: boolean = false;
    try {
      const f = fileIo.openSync(path, fileIo.OpenMode.READ_ONLY);
      fd = f.fd;
      const source: image.ImageSource = image.createImageSource(fd);
      src = source;
      const pixelMap: image.PixelMap = await source.createPixelMap();
      pm = pixelMap;
      await textRecognition.init();
      ocrInited = true;
      const r: textRecognition.TextRecognitionResult = await textRecognition.recognizeText({ pixelMap: pixelMap });
      return r.value ?? '';
    } catch (e) {
      console.error(`[DocExtract] ocr failed: ${JSON.stringify(e)}`);
      return '';
    } finally {
      // 无论识别成功与否都释放 PixelMap/ImageSource/OCR 会话，防止原生资源泄漏
      if (ocrInited) {
        try { await textRecognition.release(); } catch (e) { /* ignore */ }
      }
      if (pm !== null) {
        try { await pm.release(); } catch (e) { /* ignore */ }
      }
      if (src !== null) {
        try { await src.release(); } catch (e) { /* ignore */ }
      }
      if (fd >= 0) {
        try { fileIo.closeSync(fd); } catch (e) { /* ignore */ }
      }
    }
  }
}
