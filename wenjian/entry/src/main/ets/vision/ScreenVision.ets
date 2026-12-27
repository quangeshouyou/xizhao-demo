// 会议大屏 / 白板视觉识别：相机拍照 → 解码 → 端侧 OCR（Core Vision Kit）。
// 端侧小任务：拍照与 OCR 都在本机完成，只把识别文本送入纪要/思维图流水线。
import { cameraPicker, camera } from '@kit.CameraKit';
import { textRecognition } from '@kit.CoreVisionKit';
import { image } from '@kit.ImageKit';
import { common } from '@kit.AbilityKit';
import { BusinessError } from '@kit.BasicServicesKit';
import { fileIo } from '@kit.CoreFileKit';
import { FileUtil } from '../common/FileUtil';

export interface ScreenCaptureResult {
  text: string;
  uri: string;
}

export class ScreenVision {
  /** 打开系统相机拍一张，随后 OCR 返回文本 */
  static async capture(context: common.UIAbilityContext): Promise<ScreenCaptureResult> {
    const profile: cameraPicker.PickerProfile = {
      cameraPosition: camera.CameraPosition.CAMERA_POSITION_BACK
    };
    let picked: cameraPicker.PickerResult;
    try {
      picked = await cameraPicker.pick(context, [cameraPicker.PickerMediaType.PHOTO], profile);
    } catch (e) {
      const err: BusinessError = e as BusinessError;
      throw new Error(`相机选择器失败 ${err.code ?? ''}: ${err.message ?? ''}`);
    }
    if (picked.resultCode !== 0 || picked.resultUri.length === 0) {
      throw new Error('已取消或系统相机没有返回照片');
    }
    let source: image.ImageSource | undefined = undefined;
    let pixelMap: image.PixelMap | undefined = undefined;
    const file = fileIo.openSync(picked.resultUri, fileIo.OpenMode.READ_ONLY);
    const saved: string = FileUtil.filesPath(`scan_${Date.now()}.jpg`);
    try {
      fileIo.copyFileSync(file.fd, saved);
      // 复制后 fd 偏移不可靠，直接以已落盘的沙箱副本为解码源
      source = image.createImageSource(saved);
      if (source === undefined) {
        throw new Error('无法解码选中的照片');
      }
      pixelMap = await source.createPixelMap();
      await textRecognition.init();
      const result: textRecognition.TextRecognitionResult =
        await textRecognition.recognizeText({ pixelMap: pixelMap });
      await textRecognition.release();
      return { text: result.value, uri: saved };
    } finally {
      if (pixelMap !== undefined) {
        pixelMap.release();
      }
      if (source !== undefined) {
        source.release();
      }
      fileIo.closeSync(file);
    }
  }
}
