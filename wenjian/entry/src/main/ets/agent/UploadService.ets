// 闻简 · 文件入库辅助服务。
// 负责：系统文件/相机/相册选择、读取真实文件字节、ingest_base_url 持久化。
// 上传与列表请求在 AgentClient；本文件不做任何分类推断或本地模拟。
import { common } from '@kit.AbilityKit';
import { picker, fileIo } from '@kit.CoreFileKit';
import { photoAccessHelper } from '@kit.MediaLibraryKit';
import { camera, cameraPicker } from '@kit.CameraKit';
import { agentRepo } from './AgentRepository';
import { deriveIngestBaseUrl } from '../common/NetUrl';
import {
  AGENT_MAX_INGEST_BYTES,
  AgentError,
  agentErrorMessage,
  agentFormatBytes
} from './AgentTypes';


/** 已读取到内存的待上传文件 */
export interface AgentPickedUpload {
  uri: string;
  name: string;
  size: number;
  data: ArrayBuffer;
}

let EncryptReadyFlag: boolean = false;

export class UploadService {
  /** 幂等初始化（入库地址已统一由犀照地址自动推导，不再单独存配置） */
  async ensureInit(context: Context): Promise<void> {
    if (!EncryptReadyFlag) {
      try { await agentRepo.ensureInit(context); } catch (e) { /* ignore */ }
      EncryptReadyFlag = true;
    }
  }

  /** 入库地址统一由 Agent 基础地址推导（:8767） */
  getIngestBaseUrl(): string {
    return deriveIngestBaseUrl(agentRepo.getConfig().baseUrl, 8767);
  }

  /** 兼容旧调用：不再单独保存入库地址（随统一配置自动推导） */
  async saveIngestBaseUrl(_url: string): Promise<void> {
  }

  /** 系统文件选择器：任意文件，单选；取消返回空串 */
  async pickDocument(context: common.UIAbilityContext): Promise<string> {
    const docPicker: picker.DocumentViewPicker = new picker.DocumentViewPicker(context);
    const options: picker.DocumentSelectOptions = new picker.DocumentSelectOptions();
    options.maxSelectNumber = 1;
    const uris: string[] = await docPicker.select(options);
    return uris.length > 0 ? uris[0] : '';
  }

  /** 系统相机拍照：返回真实照片 URI；取消返回空串 */
  async capturePhoto(context: common.UIAbilityContext): Promise<string> {
    const profile: cameraPicker.PickerProfile = {
      cameraPosition: camera.CameraPosition.CAMERA_POSITION_BACK
    };
    const result: cameraPicker.PickerResult = await cameraPicker.pick(
      context, [cameraPicker.PickerMediaType.PHOTO], profile);
    if (result.resultCode !== 0 || result.resultUri.length === 0) {
      return '';
    }
    return result.resultUri;
  }

  /** 相册选择单张照片：返回真实 URI；取消返回空串 */
  async pickPhoto(context: common.UIAbilityContext): Promise<string> {
    const photoPicker: photoAccessHelper.PhotoViewPicker = new photoAccessHelper.PhotoViewPicker();
    const options: photoAccessHelper.PhotoSelectOptions = new photoAccessHelper.PhotoSelectOptions();
    options.MIMEType = photoAccessHelper.PhotoViewMIMETypes.IMAGE_TYPE;
    options.maxSelectNumber = 1;
    const result: photoAccessHelper.PhotoSelectResult = await photoPicker.select(options);
    return result.photoUris.length > 0 ? result.photoUris[0] : '';
  }

  /** 从 URI 推断显示用文件名（不含路径），失败时用兜底名 */
  static fileNameFromUri(uri: string, fallback: string): string {
    let s: string = uri;
    const q: number = s.indexOf('?');
    if (q >= 0) {
      s = s.substring(0, q);
    }
    const slash: number = s.lastIndexOf('/');
    let name: string = slash >= 0 ? s.substring(slash + 1) : s;
    try {
      name = decodeURIComponent(name);
    } catch (e) {
      // 保持原始片段
    }
    name = name.trim();
    if (name.length === 0) {
      return fallback;
    }
    return name;
  }

  /** 读取真实文件字节；超限/空文件/读取失败均抛出可读 AgentError */
  readUpload(uri: string, fallbackName: string): AgentPickedUpload {
    let file: fileIo.File | null = null;
    try {
      file = fileIo.openSync(uri, fileIo.OpenMode.READ_ONLY);
      const stat: fileIo.Stat = fileIo.statSync(file.fd);
      const size: number = stat.size;
      if (size <= 0) {
        throw new AgentError('INGEST_FILE_EMPTY', '所选文件为空（0 字节），无法入库');
      }
      if (size > AGENT_MAX_INGEST_BYTES) {
        throw new AgentError('INGEST_FILE_TOO_LARGE',
          `文件 ${agentFormatBytes(size)} 超过后端上限 ${agentFormatBytes(AGENT_MAX_INGEST_BYTES)}`);
      }
      const data: ArrayBuffer = new ArrayBuffer(size);
      const dest: Uint8Array = new Uint8Array(data);
      const chunkSize: number = 4 * 1024 * 1024;
      let offset: number = 0;
      while (offset < size) {
        const want: number = Math.min(chunkSize, size - offset);
        const chunk: ArrayBuffer = new ArrayBuffer(want);
        // offset 是“当前 filePointer + offset”，传绝对偏移会隔块跳读；必须顺序读
        const read: number = fileIo.readSync(file.fd, chunk, { length: want });
        if (read <= 0) {
          throw new AgentError('INGEST_FILE_READ', '读取文件时提前结束，文件可能已被移动或损坏');
        }
        const src: Uint8Array = new Uint8Array(chunk);
        dest.set(read === want ? src : src.subarray(0, read), offset);
        offset += read;
      }
      return {
        uri: uri,
        name: UploadService.fileNameFromUri(uri, fallbackName),
        size: size,
        data: data
      };
    } catch (e) {
      if (e instanceof AgentError) {
        throw e;
      }
      throw new AgentError('INGEST_FILE_READ', `读取文件失败：${agentErrorMessage(e)}`);
    } finally {
      if (file !== null) {
        fileIo.closeSync(file);
      }
    }
  }
}

export const uploadService: UploadService = new UploadService();
