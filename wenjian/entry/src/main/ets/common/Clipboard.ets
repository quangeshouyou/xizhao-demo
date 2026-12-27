// 剪贴板：把诊断信息复制出来，便于反馈。
import { pasteboard } from '@kit.BasicServicesKit';

export class Clipboard {
  static async copy(text: string): Promise<void> {
    const data: pasteboard.PasteData =
      pasteboard.createData(pasteboard.MIMETYPE_TEXT_PLAIN, text);
    await pasteboard.getSystemPasteboard().setData(data);
  }
}
