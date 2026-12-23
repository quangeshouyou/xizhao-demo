// AIGC 标识（第 33 轮合规 P0）
// 依据：《人工智能生成合成内容标识办法》2025-09-01 施行 + GB 45438-2025 强制性国标。
// 要求：AI 生成的文本/音频/视频/图片必须有显式标识（用户可感知）+ 隐式标识（文件元数据 AIGC 字段）。
// 导出时确保文件含显式标识；元数据含属性信息、服务提供者编码、内容编号。

import { IdUtil } from '../common/Throttle';

/** 生成合成内容属性 */
export enum AigcContentType {
  TEXT = 'text',
  AUDIO = 'audio',
  VIDEO = 'video',
  IMAGE = 'image'
}

/** 隐式标识元数据：字段名含 AIGC 标识符号 */
export interface AigcMetadata {
  AIGC_type: AigcContentType;
  AIGC_label: string;            // 'AI生成' / 'AI辅助'
  AIGC_providerCode: string;     // 服务提供者名称或编码
  AIGC_contentId: string;        // 内容编号
  AIGC_timestamp: number;
  AIGC_watermark: string;        // 数字水印指纹（鼓励项）
}

export class AigcLabeler {
  private static instance: AigcLabeler = new AigcLabeler();
  private providerCode: string = 'meetingmaster-agent-v3';

  static getInstance(): AigcLabeler {
    return AigcLabeler.instance;
  }

  /** 显式标识：文本起始/末尾添加可见提示（字体清晰，不得刻意缩小） */
  explicitText(text: string, assisted: boolean = false): string {
    const label = assisted ? '【AI辅助整理】' : '【AI生成】';
    return `${label}\n${text}\n${label}`;
  }

  /** 显式标识：音频起始/末尾语音提示文本（交给 TTS 合成） */
  explicitAudioHint(): string {
    return '以下内容由人工智能生成。';
  }

  /** 显式标识：视频起始画面提示文本（交给渲染器绘制） */
  explicitVideoHint(): string {
    return '本视频由人工智能生成合成';
  }

  /** 隐式标识：生成含 AIGC 字段的元数据，随导出文件写入文件头 */
  buildMetadata(type: AigcContentType, assisted: boolean = false): AigcMetadata {
    const contentId = IdUtil.next('aigc');
    return {
      AIGC_type: type,
      AIGC_label: assisted ? 'AI辅助' : 'AI生成',
      AIGC_providerCode: this.providerCode,
      AIGC_contentId: contentId,
      AIGC_timestamp: Date.now(),
      AIGC_watermark: this.watermark(contentId)
    };
  }

  /** 导出带隐式标识的 JSON 文件头（写入文件元数据区） */
  wrapExport(content: string, type: AigcContentType, explicit: boolean = true): string {
    const meta = this.buildMetadata(type);
    const body = explicit ? this.explicitByType(content, type) : content;
    const header = JSON.stringify({ AIGC_metadata: meta });
    return `${header}\n${body}`;
  }

  /** 用户申请无显式标识内容：需协议明确标识义务并留存日志≥6个月（办法第九条） */
  requestNoExplicitLabel(userId: string, reason: string): boolean {
    // 记录留存对象信息（由调用方持久化），此处返回是否允许
    // 生产环境：写入不可变审计日志，保留 ≥ 180 天
    return userId.length > 0 && reason.length > 0;
  }

  private explicitByType(content: string, type: AigcContentType): string {
    switch (type) {
      case AigcContentType.TEXT:
        return this.explicitText(content);
      case AigcContentType.AUDIO:
        return `${this.explicitAudioHint()}\n${content}`;
      case AigcContentType.VIDEO:
        return `${this.explicitVideoHint()}\n${content}`;
      case AigcContentType.IMAGE:
        return `${content}\n【AI生成】`;
      default:
        return content;
    }
  }

  private watermark(contentId: string): string {
    let h = 0;
    for (let i = 0; i < contentId.length; i++) {
      h = ((h << 5) - h + contentId.charCodeAt(i)) | 0;
    }
    return `wm_${(h >>> 0).toString(16)}`;
  }
}

export const aigcLabeler: AigcLabeler = AigcLabeler.getInstance();
