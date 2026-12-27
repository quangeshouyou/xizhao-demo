// 闻简 ↔ 犀照：连上后端后自动拉取犀照已配置的 API（DeepSeek / 豆包 / 视觉），
// 写入本地后由手机直连官方 API，不经后端中转。
import { http } from '@kit.NetworkKit';
import {
  ApiConfig, DEFAULT_ASR_WS, DEFAULT_TTS_WS, DEFAULT_ASR_RESOURCE, DEFAULT_TTS_VOICE
} from '../adapters/ApiConfig';
import { agentRepo } from './AgentRepository';
import { eventBus, Topics } from '../common/EventBus';

interface SyncDeepSeek { base?: string; model?: string; key?: string; }
interface SyncDoubao {
  appid?: string; token?: string; api_key?: string;
  asr_url?: string; asr_resource?: string;
  tts_url?: string; tts_cluster?: string;
  tts_voice?: string; tts3_voice?: string; tts3_model?: string;
}
interface SyncVision { base?: string; key?: string; model?: string; }
interface SyncFace { base?: string; key?: string; }
interface SyncResp {
  ok?: boolean;
  deepseek?: SyncDeepSeek;
  doubao?: SyncDoubao;
  vision?: SyncVision;
  face?: SyncFace;
}

const FRESH_MS: number = 10 * 60 * 1000;

export class ApiConfigSync {
  private static instance: ApiConfigSync = new ApiConfigSync();
  private lastOkAt: number = 0;
  private lastConfigKey: string = '';
  private inflight: Promise<boolean> | null = null;

  constructor() {
    // 保存犀照连接配置后立即失效同步缓存
    eventBus.on('agent.config.changed', () => {
      this.lastOkAt = 0;
    });
  }

  static getInstance(): ApiConfigSync {
    return ApiConfigSync.instance;
  }

  /** 手动/外部使同步缓存失效 */
  invalidate(): void {
    this.lastOkAt = 0;
  }

  /** 连上犀照后自动同步；force=true 忽略 10 分钟缓存；并发调用复用同一个 Promise */
  async syncFromXizhao(force: boolean = false): Promise<boolean> {
    const conn = agentRepo.getConfig();
    const configured: string = conn.baseUrl.trim().replace(/\/+$/, '');
    const key: string = `${configured}|${conn.token}`;
    if (key !== this.lastConfigKey) {
      this.lastConfigKey = key;
      this.lastOkAt = 0;
    }
    if (!force && this.lastOkAt > 0 && Date.now() - this.lastOkAt < FRESH_MS) {
      return true;
    }
    if (this.inflight !== null) {
      return await this.inflight;
    }
    const task: Promise<boolean> = this.doSync(configured, conn.token);
    this.inflight = task;
    try {
      return await task;
    } finally {
      if (this.inflight === task) {
        this.inflight = null;
      }
    }
  }

  /** 只访问用户配置的地址，避免把 X-Sync-Token 发往未配置的候选 IP */
  private async doSync(base: string, token: string): Promise<boolean> {
    if (base.length === 0 || token.trim().length === 0) {
      // 未配置地址或同步令牌时不发请求（/config/ai 要求有效 X-Sync-Token）
      return false;
    }
    const obj: SyncResp | null = await this.fetchConfig(base, token);
    if (obj === null) {
      return false;
    }
    await this.apply(obj);
    this.lastOkAt = Date.now();
    eventBus.emit(Topics.CONTEXT_CHANGED, { apiSynced: true });
    return true;
  }

  /** 仅非空且非掩码的密钥才可用于更新本地配置 */
  private isUsableSecret(v: string | undefined): boolean {
    if (v === undefined) {
      return false;
    }
    const t: string = v.trim();
    if (t.length === 0) {
      return false;
    }
    // 掩码串（如 sk-****abcd / •••）不是真实密钥
    if (t.indexOf('*') >= 0 || t.indexOf('•') >= 0 || t.indexOf('···') >= 0) {
      return false;
    }
    return true;
  }

  private async fetchConfig(base: string, token: string): Promise<SyncResp | null> {
    const req = http.createHttp();
    try {
      // 不添加 Origin 请求头：服务端仅对“无 Origin 且携带有效 X-Sync-Token”的客户端返回明文密钥
      const header: Record<string, string> = {};
      const t: string = token.trim();
      if (t.length > 0) {
        header['X-Sync-Token'] = t;
      }
      const res = await req.request(`${base}/config/ai`, {
        method: http.RequestMethod.GET,
        header: header,
        expectDataType: http.HttpDataType.STRING,
        connectTimeout: 4000,
        readTimeout: 8000
      });
      if (res.responseCode !== 200) {
        return null;
      }
      const obj: SyncResp = JSON.parse(res.result as string) as SyncResp;
      return obj.ok === true ? obj : null;
    } catch (e) {
      return null;
    } finally {
      req.destroy();
    }
  }

  private async apply(obj: SyncResp): Promise<void> {
    const cfg = ApiConfig.getInstance();
    const cur = cfg.get();
    // DeepSeek 文本（直连）：只有非空真实密钥才更新，掩码/空不覆盖本地已有 key
    const ds = obj.deepseek;
    if (ds !== undefined) {
      if (this.isUsableSecret(ds.key)) {
        const dsBase: string = (ds.base !== undefined && ds.base.trim().length > 0)
          ? ds.base.trim() : (cur.deepseekBase.trim().length > 0 ? cur.deepseekBase : 'https://api.deepseek.com');
        await cfg.setDeepSeek((ds.key as string).trim(), dsBase);
      }
      if (ds.model !== undefined && ds.model.trim().length > 0) {
        await cfg.setDeepSeekModel(ds.model.trim());
      }
    }
    // 豆包语音（ASR flash 直连 + TTS 直连）
    const db = obj.doubao;
    if (db !== undefined) {
      const appIdRaw: string = db.appid ?? '';
      const apiKeyRaw: string = this.isUsableSecret(db.api_key)
        ? (db.api_key as string).trim() : (this.isUsableSecret(db.token) ? (db.token as string).trim() : '');
      const voiceRaw: string = (db.tts3_voice !== undefined && db.tts3_voice.trim().length > 0)
        ? db.tts3_voice.trim() : ((db.tts_voice !== undefined && db.tts_voice.trim().length > 0)
          ? db.tts_voice.trim() : (cur.doubaoTtsVoice.length > 0 ? cur.doubaoTtsVoice : DEFAULT_TTS_VOICE));
      const resourceRaw: string = (db.asr_resource !== undefined && db.asr_resource.trim().length > 0)
        ? db.asr_resource.trim() : (cur.asrResourceId.length > 0 ? cur.asrResourceId : DEFAULT_ASR_RESOURCE);
      const ttsUrlRaw: string = (db.tts_url !== undefined && db.tts_url.trim().length > 0)
        ? db.tts_url.trim() : (cur.doubaoTtsWs.length > 0 ? cur.doubaoTtsWs : DEFAULT_TTS_WS);
      if (apiKeyRaw.length > 0) {
        const appId: string = appIdRaw.trim().length > 0 ? appIdRaw.trim() : cur.doubaoAppId;
        await cfg.setDoubaoFull(appId, apiKeyRaw, DEFAULT_ASR_WS, ttsUrlRaw, voiceRaw, resourceRaw);
      }
      // TTS 端点/集群/模型：仅非空字段更新，避免掩码/空响应清空已有配置
      if ((db.tts_cluster !== undefined && db.tts_cluster.trim().length > 0) ||
        (db.tts3_model !== undefined && db.tts3_model.trim().length > 0) ||
        (db.tts_url !== undefined && db.tts_url.trim().length > 0)) {
        await cfg.setDoubaoTtsConfig(
          db.tts_url !== undefined ? db.tts_url.trim() : '',
          db.tts_cluster !== undefined ? db.tts_cluster.trim() : '',
          db.tts3_model !== undefined ? db.tts3_model.trim() : '');
      }
      if ((db.asr_url !== undefined && db.asr_url.trim().length > 0) ||
        (db.asr_resource !== undefined && db.asr_resource.trim().length > 0)) {
        await cfg.setAsrEndpoint(
          db.asr_url !== undefined ? db.asr_url.trim() : '',
          db.asr_resource !== undefined ? db.asr_resource.trim() : '');
      }
    }
    // 视觉理解：只有 base + 可用真实 key 同时存在才更新，不覆盖已有有效 key
    const vi = obj.vision;
    if (vi !== undefined && vi.base !== undefined && vi.base.trim().length > 0 &&
      this.isUsableSecret(vi.key)) {
      const vm: string = (vi.model !== undefined && vi.model.trim().length > 0) ? vi.model.trim() : cur.visionModel;
      await cfg.setVision(vi.base.trim(), (vi.key as string).trim(), vm);
    }
    // 人脸识别
    const face = obj.face;
    if (face !== undefined && face.base !== undefined && face.base.trim().length > 0 &&
      this.isUsableSecret(face.key)) {
      await cfg.setFace(face.base.trim(), (face.key as string).trim());
    }
  }
}

export const apiConfigSync: ApiConfigSync = ApiConfigSync.getInstance();
