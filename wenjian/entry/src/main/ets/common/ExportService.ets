// 导出服务：把纪要 Markdown 通过系统文件选择器保存到用户指定位置。
import { picker, fileIo } from '@kit.CoreFileKit';
import { common } from '@kit.AbilityKit';
import { util } from '@kit.ArkTS';
import { qcEngine } from '../qc/QcEngine';

export class ExportService {
  static async saveText(context: common.UIAbilityContext, fileName: string, text: string): Promise<string> {
    // Markdown 导出末尾统一追加质控审查提示（已包含则不重复追加）
    if (fileName.toLowerCase().endsWith('.md') && text.indexOf('## 质控审查提示') < 0) {
      text = `${text}\n\n${qcEngine.formatMarkdownSection()}`;
    }
    const docPicker: picker.DocumentViewPicker = new picker.DocumentViewPicker(context);
    const options: picker.DocumentSaveOptions = new picker.DocumentSaveOptions();
    options.newFileNames = [fileName];
    const uris: string[] = await docPicker.save(options);
    if (uris.length === 0) {
      throw new Error('EXPORT_CANCELLED');
    }
    const uri: string = uris[0];
    const file: fileIo.File = fileIo.openSync(uri,
      fileIo.OpenMode.READ_WRITE | fileIo.OpenMode.CREATE | fileIo.OpenMode.TRUNC);
    try {
      const bytes: Uint8Array = new util.TextEncoder().encodeInto(text);
      const ab: ArrayBuffer = new ArrayBuffer(bytes.length);
      new Uint8Array(ab).set(bytes);
      fileIo.writeSync(file.fd, ab);
    } finally {
      fileIo.closeSync(file);
    }
    return uri;
  }

  static async saveBytes(context: common.UIAbilityContext, fileName: string, bytes: Uint8Array): Promise<string> {
    const docPicker: picker.DocumentViewPicker = new picker.DocumentViewPicker(context);
    const options: picker.DocumentSaveOptions = new picker.DocumentSaveOptions();
    options.newFileNames = [fileName];
    const uris: string[] = await docPicker.save(options);
    if (uris.length === 0) {
      throw new Error('EXPORT_CANCELLED');
    }
    const uri: string = uris[0];
    const file: fileIo.File = fileIo.openSync(uri,
      fileIo.OpenMode.READ_WRITE | fileIo.OpenMode.CREATE | fileIo.OpenMode.TRUNC);
    try {
      const ab: ArrayBuffer = new ArrayBuffer(bytes.length);
      new Uint8Array(ab).set(bytes);
      fileIo.writeSync(file.fd, ab);
    } finally {
      fileIo.closeSync(file);
    }
    return uri;
  }
}
