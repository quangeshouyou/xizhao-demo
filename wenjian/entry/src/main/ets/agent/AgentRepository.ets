// 闻简 · 犀照直连配置仓库：persist 基础地址与可选 X-Sync-Token。
// 默认地址为桌面 Agent 常用地址；用户可在页面编辑并保存，清空表示未配置。
import { preferences } from '@kit.ArkData';
import { http } from '@kit.NetworkKit';
import { AgentConfig, DEFAULT_AGENT_BASE_URL } from './AgentTypes';
import { eventBus } from '../common/EventBus';
import { EncryptUtil } from '../data/EncryptUtil';

const STORE_NAME: string = 'xizhao_agent_conn';
const KEY_BASE_URL: string = 'agent_base_url';
const KEY_TOKEN: string = 'agent_token';

export class AgentRepository {
  private store: preferences.Preferences | null = null;
  private initializing: Promise<void> | null = null;
  private config: AgentConfig = { baseUrl: DEFAULT_AGENT_BASE_URL, token: '' };

  /** 幂等初始化；并发调用复用同一个 Promise */
  async ensureInit(context: Context): Promise<void> {
    if (this.store !== null) {
      return;
    }
    if (this.initializing !== null) {
      await this.initializing;
      return;
    }
    this.initializing = this.doInit(context);
    try {
      await this.initializing;
    } finally {
      this.initializing = null;
    }
  }

  private async probe(base: string, token: string): Promise<boolean> {
    const req: http.HttpRequest = http.createHttp();
    try {
      const h: Record<string, string> = {};
      if (token.length > 0) { h['X-Sync-Token'] = token; }
      const url: string = base.replace(/\/+$/, '') + '/ping';
      const res: http.HttpResponse = await req.request(url, {
        method: http.RequestMethod.GET,
        header: h,
        connectTimeout: 2500,
        readTimeout: 2500,
        expectDataType: http.HttpDataType.STRING
      });
      return res.responseCode === 200;
    } catch (e) {
      return false;
    } finally {
      req.destroy();
    }
  }

  private async doInit(context: Context): Promise<void> {
    try {
      if (!EncryptUtil.isReady()) {
        await EncryptUtil.init(context);
      }
      const store: preferences.Preferences = await preferences.getPreferences(context, STORE_NAME);
      this.store = store;
      const base: string = await store.get(KEY_BASE_URL, DEFAULT_AGENT_BASE_URL) as string;
      const rawToken: string = await store.get(KEY_TOKEN, '') as string;
      let token: string = rawToken;
      if (rawToken.length > 0) {
        if (EncryptUtil.isEncrypted(rawToken)) {
          try {
            token = await EncryptUtil.decrypt(rawToken);
          } catch (e) {
            console.error('[AgentRepo] decrypt agent token failed, keep ciphertext untouched');
            token = '';
          }
        } else {
          // 兼容旧版明文：读取后自动加密重写
          try {
            const enc: string = EncryptUtil.encryptSync(rawToken);
            await store.put(KEY_TOKEN, enc);
            await store.flush();
            console.warn('[AgentRepo] migrated legacy plaintext agent token to encrypted');
          } catch (e) {
            console.error('[AgentRepo] migrate agent token failed');
          }
        }
      }
      this.config = { baseUrl: base, token: token };
      // 不再自动把用户配置重置回默认地址：后端暂未启动/离线时保留用户配置，避免 IP 被悄悄改掉
    } catch (e) {
      console.error('[AgentRepo] init failed');
      this.store = null;
      this.config = { baseUrl: DEFAULT_AGENT_BASE_URL, token: '' };
    }
  }

  getConfig(): AgentConfig {
    return { baseUrl: this.config.baseUrl, token: this.config.token };
  }

  isConfigured(): boolean {
    return this.config.baseUrl.trim().length > 0;
  }

  /** 保存配置（自动去首尾空白）；空地址表示停用直连 */
  async saveConfig(baseUrl: string, token: string): Promise<void> {
    this.config = { baseUrl: baseUrl.trim(), token: token.trim() };
    // 配置变化后让 API 同步缓存失效，避免继续使用旧地址的缓存结果
    eventBus.emit('agent.config.changed', { baseUrl: this.config.baseUrl });
    if (this.store === null) {
      return;
    }
    try {
      await this.store.put(KEY_BASE_URL, this.config.baseUrl);
      if (this.config.token.length === 0) {
        await this.store.put(KEY_TOKEN, '');
      } else if (EncryptUtil.isReady()) {
        const enc: string = await EncryptUtil.encrypt(this.config.token);
        await this.store.put(KEY_TOKEN, enc);
      } else {
        // 加密不可用时保留原有已落盘密文，绝不写入明文
        console.error('[AgentRepo] crypto not ready, keep previous encrypted token');
      }
      await this.store.flush();
    } catch (e) {
      console.error('[AgentRepo] save config failed');
    }
  }
}

export const agentRepo: AgentRepository = new AgentRepository();
