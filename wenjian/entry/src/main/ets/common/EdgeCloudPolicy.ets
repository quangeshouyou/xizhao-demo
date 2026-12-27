// 端云职责治理（用户明确决策：API 优先，端侧仅辅助）
// 端侧太慢，不承担识别/生成主任务。职责划分：
//   云端 API（豆包 ASR/TTS + DeepSeek 工具调用）：语音识别、配音、意图解析、结构化摘要、图谱推理、视频分镜。
//   端侧辅助（轻量/低延迟/隐私）：VAD 分段、声纹 embedding、音频降噪、结果缓存、唤醒词、加密存储。
// 本模块提供职责判定与隐私链路守卫，防止"端侧处理的数据又被上传"抵消隐私意义。

import { auditLog } from '../security/AuditLog';

/** 任务归属 */
export enum TaskOwner {
  CLOUD_API = 'cloud_api',        // 必须走 API（豆包/DeepSeek）
  EDGE_ASSIST = 'edge_assist',    // 端侧辅助（轻量低延迟）
  HYBRID = 'hybrid'               // 端侧预处理 + 云端主处理
}

/** 任务类型 */
export enum TaskKind {
  ASR = 'asr',                       // 语音识别 → 豆包
  TTS = 'tts',                       // 配音 → 豆包 SeedTTS
  INTENT = 'intent',                 // 意图解析 → DeepSeek
  SUMMARIZE = 'summarize',           // 结构化摘要 → DeepSeek
  MINDMAP = 'mindmap',               // 图谱推理 → DeepSeek
  STORYBOARD = 'storyboard',         // 视频分镜 → DeepSeek
  VAD = 'vad',                       // 端点检测 → 端侧
  VOICEPRINT = 'voiceprint',         // 声纹 embedding → 端侧
  DENOISE = 'denoise',               // 降噪 → 端侧
  CACHE = 'cache',                   // 缓存 → 端侧
  WAKEWORD = 'wakeword',             // 唤醒词 → 端侧
  ENCRYPT = 'encrypt'                // 加密 → 端侧
}

/** 数据敏感级别（端云隐私链路守卫用） */
export enum DataSensitivity {
  PUBLIC = 'public',
  INTERNAL = 'internal',
  SENSITIVE = 'sensitive',        // 逐字稿、声纹、密钥
  BIOMETRIC = 'biometric'         // 声纹原始样本
}

export interface RoutingDecision {
  owner: TaskOwner;
  reason: string;
  allowCloudUpload: boolean;
}

export class EdgeCloudPolicy {
  private static instance: EdgeCloudPolicy = new EdgeCloudPolicy();

  static getInstance(): EdgeCloudPolicy {
    return EdgeCloudPolicy.instance;
  }

  /** 判定任务归属：识别/生成类一律云端 API，辅助类才端侧 */
  route(kind: TaskKind): RoutingDecision {
    switch (kind) {
      case TaskKind.ASR:
      case TaskKind.TTS:
        return {
          owner: TaskOwner.CLOUD_API,
          reason: '语音识别/配音必须走豆包 API（端侧太慢），断网才降级端侧兜底',
          allowCloudUpload: true
        };
      case TaskKind.INTENT:
      case TaskKind.SUMMARIZE:
      case TaskKind.MINDMAP:
      case TaskKind.STORYBOARD:
        return {
          owner: TaskOwner.CLOUD_API,
          reason: '意图/摘要/图谱/分镜走 DeepSeek API（Function Calling + JSON Output）',
          allowCloudUpload: true
        };
      case TaskKind.VAD:
      case TaskKind.VOICEPRINT:
      case TaskKind.DENOISE:
      case TaskKind.CACHE:
      case TaskKind.WAKEWORD:
      case TaskKind.ENCRYPT:
        return {
          owner: TaskOwner.EDGE_ASSIST,
          reason: '轻量低延迟辅助任务，端侧本地完成，不上传',
          allowCloudUpload: false
        };
      default:
        return {
          owner: TaskOwner.CLOUD_API,
          reason: '未知任务默认走 API（保守）',
          allowCloudUpload: false
        };
    }
  }

  /**
   * 隐私链路守卫：端侧已处理的数据若要上传云端，必须满足：
   * 条件一：非生物特征原始样本；条件二：用户已授权云端；条件三：任务本身允许上传。
   * 防止"端侧处理的隐私数据又被上传"抵消隐私意义（第 52 轮鸿蒙官方警告）。
   */
  guardCloudUpload(kind: TaskKind, sensitivity: DataSensitivity, cloudConsent: boolean): boolean {
    if (sensitivity === DataSensitivity.BIOMETRIC) {
      auditLog.append('PRIVACY_BLOCK', 'edge_cloud', '拒绝上传声纹原始样本/生物特征');
      return false;
    }
    if (sensitivity === DataSensitivity.SENSITIVE && !cloudConsent) {
      auditLog.append('PRIVACY_BLOCK', 'edge_cloud', '敏感数据未获云端授权，拒绝上传');
      return false;
    }
    const decision = this.route(kind);
    if (!decision.allowCloudUpload) {
      auditLog.append('PRIVACY_BLOCK', 'edge_cloud', `任务 ${kind} 属端侧辅助，禁止上传`);
      return false;
    }
    return true;
  }

  /** 端侧能力基准测试提示（设备碎片化：不同档位 NPU 算力差距大） */
  benchmarkHint(): string {
    return '首次在目标机型跑一轮端侧能力基准，标定 VAD/声纹/降噪实际表现；识别生成一律以 API 为准。';
  }
}

export const edgeCloudPolicy: EdgeCloudPolicy = EdgeCloudPolicy.getInstance();
