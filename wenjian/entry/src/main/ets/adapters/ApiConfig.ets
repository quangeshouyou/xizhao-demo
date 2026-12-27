// API 配置：密钥与外部服务端点由用户在设置页配置，持久化到本地，不硬编码。
// 覆盖：豆包 ASR/TTS（火山引擎）、DeepSeek、外部视频渲染服务。
import { preferences } from '@kit.ArkData';
import { BusinessError } from '@kit.BasicServicesKit';
import { EncryptUtil } from '../data/EncryptUtil';

const STORE_NAME: string = 'meetingmaster_api_config';
const KEY_DOUBAO_KEY: string = 'doubao_api_key';
const KEY_DOUBAO_APP_ID: string = 'doubao_app_id';
const KEY_DOUBAO_ASR_WS: string = 'doubao_asr_ws';
const KEY_DOUBAO_TTS_WS: string = 'doubao_tts_ws';
const KEY_DOUBAO_TTS_VOICE: string = 'doubao_tts_voice';
const KEY_ASR_RESOURCE_ID: string = 'asr_resource_id';
const KEY_ASR_LANGUAGE: string = 'asr_language';
const KEY_DEEPSEEK_KEY: string = 'deepseek_api_key';
const KEY_DEEPSEEK_BASE: string = 'deepseek_base_url';
const KEY_RENDER_SERVICE: string = 'render_service_url';
const KEY_RENDER_KEY: string = 'render_api_key';
const KEY_VISION_BASE: string = 'vision_base_url';
const KEY_VISION_KEY: string = 'vision_api_key';
const KEY_VISION_MODEL: string = 'vision_model';
const KEY_LOCAL_BASE: string = 'local_base_url';
const KEY_LOCAL_CHAT: string = 'local_chat_model';
const KEY_LOCAL_EMBED: string = 'local_embed_model';
const KEY_UNIFIED_DEEPSEEK: string = 'unified_deepseek';
const KEY_ASR_BACKEND: string = 'asr_backend';
const KEY_LOCAL_KEY: string = 'local_api_key';
const KEY_ASR_URL: string = 'asr_flash_url';
const KEY_DOUBAO_TTS_CLUSTER: string = 'doubao_tts_cluster';
const KEY_DOUBAO_TTS3_MODEL: string = 'doubao_tts3_model';
const KEY_DEEPSEEK_MODEL: string = 'deepseek_model';
const KEY_FACE_BASE: string = 'face_base_url';
const KEY_FACE_KEY: string = 'face_api_key';

export const DEFAULT_ASR_WS: string = 'wss://openspeech.bytedance.com/api/v3/sauc/bigmodel';
export const DEFAULT_TTS_WS: string = 'https://openspeech.bytedance.com/api/v1/tts';
export const DEFAULT_ASR_RESOURCE: string = 'volc.bigasr.sauc.duration';
export const DEFAULT_TTS_VOICE: string = 'BV700_streaming';
export const DEFAULT_TTS_CLUSTER: string = 'volcano_tts';
export const DEFAULT_DEEPSEEK_MODEL: string = 'deepseek-chat';
// 豆包大模型录音文件识别（flash，非流式），与犀照后端同名端点
export const DEFAULT_ASR_FLASH_URL: string = 'https://openspeech.bytedance.com/api/v3/auc/bigmodel/recognize/flash';

// 审核用预置默认配置（首次运行且本地尚无配置时自动写入；用户自行保存过的配置不会被覆盖）
const DEFAULT_REVIEW_DEEPSEEK_KEY: string = '';
const DEFAULT_REVIEW_DOUBAO_KEY: string = '';
const DEFAULT_REVIEW_DOUBAO_APPID: string = '';
const DEFAULT_REVIEW_DS_MODEL: string = 'deepseek-flash';
const DEFAULT_REVIEW_TTS_URL: string = 'https://openspeech.bytedance.com/api/v1/tts';
const DEFAULT_REVIEW_TTS_VOICE: string = 'multi_female_wenroushunv_v3_uranus_bigtts';
const DEFAULT_REVIEW_TTS3_MODEL: string = 'doubao-seed-tts-3.0';
const DEFAULT_REVIEW_ASR_RESOURCE: string = 'volc.bigasr.auc_turbo';

export interface ApiConfigSnapshot {
  doubaoKey: string;
  doubaoAppId: string;
  doubaoAsrWs: string;
  doubaoTtsWs: string;
  doubaoTtsVoice: string;
  doubaoTtsCluster: string;
  doubaoTts3Model: string;
  asrResourceId: string;
  asrLanguage: string;
  asrUrl: string;
  deepseekKey: string;
  deepseekBase: string;
  deepseekModel: string;
  renderServiceUrl: string;
  renderApiKey: string;
  visionBase: string;
  visionKey: string;
  visionModel: string;
  faceBase: string;
  faceKey: string;
  localBase: string;
  localChatModel: string;
  localEmbedModel: string;
  localKey: string;
  unifiedDeepSeek: boolean;
  asrBackend: string;
  doubaoConfigured: boolean;
  deepseekConfigured: boolean;
  renderConfigured: boolean;
  visionConfigured: boolean;
  faceConfigured: boolean;
  localConfigured: boolean;
}

export class ApiConfig {
  private static instance: ApiConfig = new ApiConfig();
  private store: preferences.Preferences | null = null;
  private cache: ApiConfigSnapshot = {
    doubaoKey: '', doubaoAppId: '',
    doubaoAsrWs: DEFAULT_ASR_WS, doubaoTtsWs: DEFAULT_TTS_WS,
    doubaoTtsVoice: DEFAULT_TTS_VOICE, doubaoTtsCluster: DEFAULT_TTS_CLUSTER,
    doubaoTts3Model: '', asrResourceId: DEFAULT_ASR_RESOURCE,
    asrLanguage: 'zh-CN', asrUrl: DEFAULT_ASR_FLASH_URL,
    deepseekKey: '', deepseekBase: 'https://api.deepseek.com', deepseekModel: DEFAULT_DEEPSEEK_MODEL,
    renderServiceUrl: '', renderApiKey: '',
    visionBase: '', visionKey: '', visionModel: '',
    faceBase: '', faceKey: '',
    localBase: 'http://127.0.0.1:11434/v1', localChatModel: 'qwen3.5:9b', localEmbedModel: 'bge-m3', localKey: '',
    unifiedDeepSeek: false, asrBackend: 'auto',
    doubaoConfigured: false, deepseekConfigured: false, renderConfigured: false,
    visionConfigured: false, faceConfigured: false, localConfigured: false
  };

  static getInstance(): ApiConfig {
    return ApiConfig.instance;
  }

  /** 读取密钥字段：密文解密；旧明文自动加密重写迁移（不打印密钥内容） */
  private async readSecret(keyName: string): Promise<string> {
    const st: preferences.Preferences | null = this.store;
    if (st === null) {
      return '';
    }
    const raw: string = await st.get(keyName, '') as string;
    if (raw.length === 0) {
      return '';
    }
    if (EncryptUtil.isEncrypted(raw)) {
      try {
        return await EncryptUtil.decrypt(raw);
      } catch (e) {
        console.error(`[ApiConfig] decrypt ${keyName} failed, keep ciphertext untouched`);
        return '';
      }
    }
    // 兼容旧版明文：读取后立即加密重写
    try {
      const enc: string = EncryptUtil.encryptSync(raw);
      await st.put(keyName, enc);
      await st.flush();
      console.warn(`[ApiConfig] migrated legacy plaintext ${keyName} to encrypted`);
    } catch (e) {
      console.error(`[ApiConfig] migrate ${keyName} failed`);
    }
    return raw;
  }

  private async encSecret(keyName: string, plain: string): Promise<string | null> {
    if (plain.length === 0) {
      return '';
    }
    try {
      if (!EncryptUtil.isReady()) {
        console.error(`[ApiConfig] encrypt ${keyName} skipped: crypto not ready`);
        return null;
      }
      return await EncryptUtil.encrypt(plain);
    } catch (e) {
      console.error(`[ApiConfig] encrypt ${keyName} failed`);
      return null;
    }
  }

  async init(context: Context): Promise<void> {
    try {
      if (!EncryptUtil.isReady()) {
        await EncryptUtil.init(context);
      }
      this.store = await preferences.getPreferences(context, STORE_NAME);
      const dk: string = await this.readSecret(KEY_DOUBAO_KEY);
      const appId: string = await this.store.get(KEY_DOUBAO_APP_ID, '') as string;
      const dasr: string = await this.store.get(KEY_DOUBAO_ASR_WS, DEFAULT_ASR_WS) as string;
      const dtts: string = await this.store.get(KEY_DOUBAO_TTS_WS, DEFAULT_TTS_WS) as string;
      const ttsVoice: string = await this.store.get(KEY_DOUBAO_TTS_VOICE, DEFAULT_TTS_VOICE) as string;
      const rid: string = await this.store.get(KEY_ASR_RESOURCE_ID, DEFAULT_ASR_RESOURCE) as string;
      const alang: string = await this.store.get(KEY_ASR_LANGUAGE, 'zh-CN') as string;
      const sk: string = await this.readSecret(KEY_DEEPSEEK_KEY);
      const sb: string = await this.store.get(KEY_DEEPSEEK_BASE, 'https://api.deepseek.com') as string;
      const rs: string = await this.store.get(KEY_RENDER_SERVICE, '') as string;
      const rk: string = await this.readSecret(KEY_RENDER_KEY);
      const vb: string = await this.store.get(KEY_VISION_BASE, '') as string;
      const vk: string = await this.readSecret(KEY_VISION_KEY);
      const vm: string = await this.store.get(KEY_VISION_MODEL, '') as string;
      const lb: string = await this.store.get(KEY_LOCAL_BASE, 'http://127.0.0.1:11434/v1') as string;
      const lc: string = await this.store.get(KEY_LOCAL_CHAT, 'qwen3.5:9b') as string;
      const le: string = await this.store.get(KEY_LOCAL_EMBED, 'bge-m3') as string;
      const lk: string = await this.readSecret(KEY_LOCAL_KEY);
      const ud: boolean = await this.store.get(KEY_UNIFIED_DEEPSEEK, false) as boolean;
      const ab: string = await this.store.get(KEY_ASR_BACKEND, 'auto') as string;
      const au: string = await this.store.get(KEY_ASR_URL, DEFAULT_ASR_FLASH_URL) as string;
      const ttsCluster: string = await this.store.get(KEY_DOUBAO_TTS_CLUSTER, DEFAULT_TTS_CLUSTER) as string;
      const tts3Model: string = await this.store.get(KEY_DOUBAO_TTS3_MODEL, '') as string;
      const dsModel: string = await this.store.get(KEY_DEEPSEEK_MODEL, DEFAULT_DEEPSEEK_MODEL) as string;
      const fb: string = await this.store.get(KEY_FACE_BASE, '') as string;
      const fk: string = await this.readSecret(KEY_FACE_KEY);
      // 审核用预置：本地尚无配置时写入默认 DeepSeek / 豆包凭据（已配置过的用户不受影响）
      let dk2: string = dk;
      let appId2: string = appId;
      let sk2: string = sk;
      let dtts2: string = dtts;
      let tv2: string = ttsVoice;
      let rid2: string = rid;
      let dsModel2: string = dsModel;
      let tts3m2: string = tts3Model;
      let seeded: boolean = false;
      if (dk2.length === 0) {
        dk2 = DEFAULT_REVIEW_DOUBAO_KEY;
        const e1 = await this.encSecret(KEY_DOUBAO_KEY, dk2);
        if (e1 !== null && e1.length > 0) { await this.store.put(KEY_DOUBAO_KEY, e1); }
        if (appId2.length === 0) { appId2 = DEFAULT_REVIEW_DOUBAO_APPID; await this.store.put(KEY_DOUBAO_APP_ID, appId2); }
        dtts2 = DEFAULT_REVIEW_TTS_URL; await this.store.put(KEY_DOUBAO_TTS_WS, dtts2);
        tv2 = DEFAULT_REVIEW_TTS_VOICE; await this.store.put(KEY_DOUBAO_TTS_VOICE, tv2);
        rid2 = DEFAULT_REVIEW_ASR_RESOURCE; await this.store.put(KEY_ASR_RESOURCE_ID, rid2);
        tts3m2 = DEFAULT_REVIEW_TTS3_MODEL; await this.store.put(KEY_DOUBAO_TTS3_MODEL, tts3m2);
        seeded = true;
      }
      if (sk2.length === 0) {
        sk2 = DEFAULT_REVIEW_DEEPSEEK_KEY;
        const e2 = await this.encSecret(KEY_DEEPSEEK_KEY, sk2);
        if (e2 !== null && e2.length > 0) { await this.store.put(KEY_DEEPSEEK_KEY, e2); }
        dsModel2 = DEFAULT_REVIEW_DS_MODEL; await this.store.put(KEY_DEEPSEEK_MODEL, dsModel2);
        seeded = true;
      }
      let vb2: string = vb;
      let vk2: string = vk;
      let vm2: string = vm;
      if (vb2.length === 0 && vk2.length === 0) {
        // 视觉分析同样使用 DeepSeek Key（OpenAI 兼容多模态接口）
        vb2 = 'https://api.deepseek.com';
        vk2 = sk2;
        vm2 = dsModel2.length > 0 ? dsModel2 : DEFAULT_REVIEW_DS_MODEL;
        await this.store.put(KEY_VISION_BASE, vb2);
        const ev = await this.encSecret(KEY_VISION_KEY, vk2);
        if (ev !== null && ev.length > 0) { await this.store.put(KEY_VISION_KEY, ev); }
        await this.store.put(KEY_VISION_MODEL, vm2);
        seeded = true;
      }
      if (seeded) { try { await this.store.flush(); } catch (e3) {} }
      this.cache = {
        doubaoKey: dk2, doubaoAppId: appId2,
        doubaoAsrWs: dasr, doubaoTtsWs: dtts2,
        doubaoTtsVoice: tv2,
        doubaoTtsCluster: ttsCluster.length > 0 ? ttsCluster : DEFAULT_TTS_CLUSTER,
        doubaoTts3Model: tts3m2, asrResourceId: rid2,
        asrLanguage: alang.length > 0 ? alang : 'zh-CN',
        asrUrl: au.length > 0 ? au : DEFAULT_ASR_FLASH_URL,
        deepseekKey: sk2, deepseekBase: sb,
        deepseekModel: dsModel2.length > 0 ? dsModel2 : DEFAULT_DEEPSEEK_MODEL,
        renderServiceUrl: rs, renderApiKey: rk,
        visionBase: vb2, visionKey: vk2, visionModel: vm2,
        faceBase: fb, faceKey: fk,
        localBase: lb, localChatModel: lc, localEmbedModel: le, localKey: lk, unifiedDeepSeek: ud, asrBackend: ab,
        doubaoConfigured: dk2.length > 0,
        deepseekConfigured: sk2.length > 0,
        renderConfigured: rs.length > 0,
        visionConfigured: vb2.length > 0 && vk2.length > 0,
        faceConfigured: fb.length > 0 && fk.length > 0,
        localConfigured: lb.length > 0 && lc.length > 0
      };
    } catch (e) {
      console.error(`[ApiConfig] init error: ${JSON.stringify(e)}`);
    }
  }

  get(): ApiConfigSnapshot {
    return this.cache;
  }

  /** 兼容旧设置入口：仅填 token/asr/tts，AppId 需另行设置 */
  async setDoubao(key: string, asrWs: string, ttsWs: string): Promise<void> {
    this.cache.doubaoKey = key;
    this.cache.doubaoAsrWs = asrWs.length > 0 ? asrWs : DEFAULT_ASR_WS;
    this.cache.doubaoTtsWs = ttsWs.length > 0 ? ttsWs : DEFAULT_TTS_WS;
    this.cache.doubaoConfigured = key.length > 0 && this.cache.doubaoAppId.length > 0;
    await this.persist();
  }

  /** 完整豆包配置：AppId + AccessToken + 端点 + 音色 + ASR 资源 ID */
  async setDoubaoFull(appId: string, accessToken: string, asrWs: string, ttsWs: string,
    ttsVoice: string, asrResourceId: string): Promise<void> {
    this.cache.doubaoAppId = appId;
    this.cache.doubaoKey = accessToken;
    this.cache.doubaoAsrWs = asrWs.length > 0 ? asrWs : DEFAULT_ASR_WS;
    this.cache.doubaoTtsWs = ttsWs.length > 0 ? ttsWs : DEFAULT_TTS_WS;
    this.cache.doubaoTtsVoice = ttsVoice.length > 0 ? ttsVoice : DEFAULT_TTS_VOICE;
    this.cache.asrResourceId = asrResourceId.length > 0 ? asrResourceId : DEFAULT_ASR_RESOURCE;
    // 新版 API Key 直连 flash ASR 不强制要求 AppId
    this.cache.doubaoConfigured = accessToken.length > 0;
    await this.persist();
  }

  /** 豆包 TTS 端点/集群/模型（从犀照同步或手填） */
  async setDoubaoTtsConfig(url: string, cluster: string, model: string): Promise<void> {
    if (url.length > 0) {
      this.cache.doubaoTtsWs = url;
    }
    if (cluster.length > 0) {
      this.cache.doubaoTtsCluster = cluster;
    }
    if (model.length > 0) {
      this.cache.doubaoTts3Model = model;
    }
    await this.persist();
  }

  /** DeepSeek 模型名（从犀照同步或手填） */
  async setDeepSeekModel(model: string): Promise<void> {
    this.cache.deepseekModel = model.length > 0 ? model : DEFAULT_DEEPSEEK_MODEL;
    await this.persist();
  }

  /** 人脸识别接口（从犀照同步） */
  async setFace(base: string, key: string): Promise<void> {
    this.cache.faceBase = base;
    this.cache.faceKey = key;
    this.cache.faceConfigured = base.length > 0 && key.length > 0;
    await this.persist();
  }

  async setLocalKey(key: string): Promise<void> {
    this.cache.localKey = key;
    await this.persist();
  }

  async setAsrBackend(backend: string): Promise<void> {
    this.cache.asrBackend = backend;
    await this.persist();
  }

  /** ASR 端点与资源（从犀照同步或手填） */
  async setAsrEndpoint(url: string, resource: string): Promise<void> {
    if (url.length > 0) {
      this.cache.asrUrl = url;
    }
    if (resource.length > 0) {
      this.cache.asrResourceId = resource;
    }
    await this.persist();
  }

  /** 识别语言/方言代码（豆包大模型 ASR 的 language 字段，默认 zh-CN） */
  async setAsrLanguage(lang: string): Promise<void> {
    this.cache.asrLanguage = lang.trim().length > 0 ? lang.trim() : 'zh-CN';
    await this.persist();
  }

  async setUnifiedDeepSeek(on: boolean): Promise<void> {
    this.cache.unifiedDeepSeek = on;
    await this.persist();
  }

  /** 本地模型（Ollama/vLLM 的 OpenAI 兼容地址） */
  async setLocal(base: string, chatModel: string, embedModel: string): Promise<void> {
    this.cache.localBase = base;
    this.cache.localChatModel = chatModel;
    this.cache.localEmbedModel = embedModel;
    this.cache.localConfigured = base.length > 0 && chatModel.length > 0;
    await this.persist();
  }

  /** 视觉理解 API（动作/手势/会场/标语） */
  async setVision(base: string, key: string, model: string): Promise<void> {
    this.cache.visionBase = base;
    this.cache.visionKey = key;
    this.cache.visionModel = model;
    this.cache.visionConfigured = base.length > 0 && key.length > 0;
    await this.persist();
  }

  async setDeepSeek(key: string, base: string): Promise<void> {
    this.cache.deepseekKey = key;
    this.cache.deepseekBase = base.length > 0 ? base : 'https://api.deepseek.com';
    this.cache.deepseekConfigured = key.length > 0;
    await this.persist();
  }

  /** 第三方视频生成 API（非自建服务端）：端点 + 密钥，HAP 直连 */
  async setRenderService(url: string, key: string): Promise<void> {
    this.cache.renderServiceUrl = url;
    this.cache.renderApiKey = key;
    this.cache.renderConfigured = url.length > 0;
    await this.persist();
  }

  private async putSecret(keyName: string, plain: string): Promise<void> {
    const st: preferences.Preferences | null = this.store;
    if (st === null) {
      return;
    }
    const enc: string | null = await this.encSecret(keyName, plain);
    if (enc === null) {
      // 加密不可用时保留原有已落盘密文，绝不写入明文
      return;
    }
    try {
      await st.put(keyName, enc);
    } catch (e) {
      console.error(`[ApiConfig] put ${keyName} failed`);
    }
  }

  private async persist(): Promise<void> {
    if (this.store === null) {
      return;
    }
    try {
      await this.putSecret(KEY_DOUBAO_KEY, this.cache.doubaoKey);
      await this.store.put(KEY_DOUBAO_APP_ID, this.cache.doubaoAppId);
      await this.store.put(KEY_DOUBAO_ASR_WS, this.cache.doubaoAsrWs);
      await this.store.put(KEY_DOUBAO_TTS_WS, this.cache.doubaoTtsWs);
      await this.store.put(KEY_DOUBAO_TTS_VOICE, this.cache.doubaoTtsVoice);
      await this.store.put(KEY_DOUBAO_TTS_CLUSTER, this.cache.doubaoTtsCluster);
      await this.store.put(KEY_DOUBAO_TTS3_MODEL, this.cache.doubaoTts3Model);
      await this.store.put(KEY_ASR_RESOURCE_ID, this.cache.asrResourceId);
      await this.store.put(KEY_ASR_LANGUAGE, this.cache.asrLanguage);
      await this.store.put(KEY_ASR_URL, this.cache.asrUrl);
      await this.putSecret(KEY_DEEPSEEK_KEY, this.cache.deepseekKey);
      await this.store.put(KEY_DEEPSEEK_BASE, this.cache.deepseekBase);
      await this.store.put(KEY_DEEPSEEK_MODEL, this.cache.deepseekModel);
      await this.store.put(KEY_RENDER_SERVICE, this.cache.renderServiceUrl);
      await this.putSecret(KEY_RENDER_KEY, this.cache.renderApiKey);
      await this.store.put(KEY_VISION_BASE, this.cache.visionBase);
      await this.putSecret(KEY_VISION_KEY, this.cache.visionKey);
      await this.store.put(KEY_VISION_MODEL, this.cache.visionModel);
      await this.store.put(KEY_FACE_BASE, this.cache.faceBase);
      await this.putSecret(KEY_FACE_KEY, this.cache.faceKey);
      await this.store.put(KEY_LOCAL_BASE, this.cache.localBase);
      await this.store.put(KEY_LOCAL_CHAT, this.cache.localChatModel);
      await this.store.put(KEY_LOCAL_EMBED, this.cache.localEmbedModel);
      await this.store.put(KEY_UNIFIED_DEEPSEEK, this.cache.unifiedDeepSeek);
      await this.putSecret(KEY_LOCAL_KEY, this.cache.localKey);
      await this.store.put(KEY_ASR_BACKEND, this.cache.asrBackend);
      await this.store.flush();
    } catch (e) {
      const err = e as BusinessError;
      console.error(`[ApiConfig] persist error: ${err.code} ${err.message}`);
    }
  }
}
