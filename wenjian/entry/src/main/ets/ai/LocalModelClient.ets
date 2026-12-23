// 本地模型客户端：连接鸿蒙「本地AI模型管理」暴露的 127.0.0.1:11434。
// 同时兼容 OpenAI 兼容接口（/v1）与 Ollama 原生接口（/api），自动择优。
import { http } from '@kit.NetworkKit';
import { ApiConfig } from '../adapters/ApiConfig';
import { ChatMessage } from '../adapters/DeepSeekAdapter';

interface LocalChatBody {
  model: string;
  messages: ChatMessage[];
  temperature: number;
  max_tokens: number;
  stream: boolean;
}

interface LocalMsg {
  content?: string;
}

interface LocalChoice {
  message?: LocalMsg;
}

interface LocalChatResp {
  choices?: LocalChoice[];
}

interface EmbeddingBody {
  model: string;
  input: string[];
}

interface EmbeddingItem {
  embedding?: number[];
}

interface EmbeddingResp {
  data?: EmbeddingItem[];
}

interface ModelItem {
  id?: string;
}

interface ModelsResp {
  data?: ModelItem[];
}

interface OllamaModel {
  name?: string;
}

interface OllamaTags {
  models?: OllamaModel[];
}

interface NativeChatBody {
  model: string;
  messages: ChatMessage[];
  stream: boolean;
}

interface OllamaChatResp {
  message?: LocalMsg;
}

interface OllamaEmbedBody {
  model: string;
  prompt: string;
}

interface OllamaEmbedResp {
  embedding?: number[];
}

export class LocalModelClient {
  private static probeCache: boolean | null = null;
  private static probeAt: number = 0;
  private static probeKey: string = '';
  private static readonly PROBE_TTL_OK_MS: number = 30000;
  private static readonly PROBE_TTL_FAIL_MS: number = 10000;

  private static configKey(): string {
    const c = ApiConfig.getInstance().get();
    return `${c.localBase}|${c.localKey}`;
  }

  private static base(): string {
    const b: string = ApiConfig.getInstance().get().localBase;
    return b.endsWith('/') ? b.substring(0, b.length - 1) : b;
  }

  private static root(): string {
    const b: string = LocalModelClient.base();
    return b.endsWith('/v1') ? b.substring(0, b.length - 3) : b;
  }

  private static chatModel(): string {
    return ApiConfig.getInstance().get().localChatModel;
  }

  private static embedModel(): string {
    return ApiConfig.getInstance().get().localEmbedModel;
  }

  private static headers(): Record<string, string> {
    const key: string = ApiConfig.getInstance().get().localKey;
    const h: Record<string, string> = { 'Content-Type': 'application/json' };
    if (key.length > 0) {
      h['Authorization'] = `Bearer ${key}`;
    }
    return h;
  }

  private static async post(url: string, body: string): Promise<string> {
    const req = http.createHttp();
    try {
      const res = await req.request(url, {
        method: http.RequestMethod.POST,
        header: LocalModelClient.headers(),
        extraData: body,
        expectDataType: http.HttpDataType.STRING,
        connectTimeout: 4000,
        readTimeout: 90000
      });
      if (res.responseCode !== 200) {
        throw new Error(`LOCAL_HTTP_${res.responseCode}`);
      }
      return res.result as string;
    } finally {
      req.destroy();
    }
  }

  private static async get(url: string): Promise<string> {
    const req = http.createHttp();
    try {
      const res = await req.request(url, {
        method: http.RequestMethod.GET,
        header: LocalModelClient.headers(),
        connectTimeout: 2500,
        readTimeout: 6000
      });
      if (res.responseCode !== 200) {
        throw new Error(`LOCAL_HTTP_${res.responseCode}`);
      }
      return res.result as string;
    } finally {
      req.destroy();
    }
  }

  /** 探测本地服务（OpenAI /v1 或 Ollama /api）；缓存按 TTL 与配置变化失效 */
  static async available(force: boolean = false): Promise<boolean> {
    const key: string = LocalModelClient.configKey();
    const now: number = Date.now();
    if (!force && LocalModelClient.probeCache !== null && LocalModelClient.probeKey === key) {
      const ttl: number = LocalModelClient.probeCache
        ? LocalModelClient.PROBE_TTL_OK_MS : LocalModelClient.PROBE_TTL_FAIL_MS;
      if (now - LocalModelClient.probeAt < ttl) {
        return LocalModelClient.probeCache;
      }
    }
    try {
      await LocalModelClient.get(`${LocalModelClient.base()}/models`);
      LocalModelClient.probeCache = true;
      LocalModelClient.probeAt = Date.now();
      LocalModelClient.probeKey = key;
      return true;
    } catch (e) {
      try {
        await LocalModelClient.get(`${LocalModelClient.root()}/api/tags`);
        LocalModelClient.probeCache = true;
        LocalModelClient.probeAt = Date.now();
        LocalModelClient.probeKey = key;
        return true;
      } catch (e2) {
        LocalModelClient.probeCache = false;
        LocalModelClient.probeAt = Date.now();
        LocalModelClient.probeKey = key;
        return false;
      }
    }
  }

  static async listModels(): Promise<string[]> {
    const out: string[] = [];
    try {
      const raw: string = await LocalModelClient.get(`${LocalModelClient.base()}/models`);
      const obj: ModelsResp = JSON.parse(raw) as ModelsResp;
      for (const m of (obj.data ?? [])) {
        if (m.id !== undefined) {
          out.push(m.id);
        }
      }
    } catch (e) {
      // ignore
    }
    if (out.length === 0) {
      try {
        const raw: string = await LocalModelClient.get(`${LocalModelClient.root()}/api/tags`);
        const obj: OllamaTags = JSON.parse(raw) as OllamaTags;
        for (const m of (obj.models ?? [])) {
          if (m.name !== undefined) {
            out.push(m.name);
          }
        }
      } catch (e) {
        // ignore
      }
    }
    return out;
  }

  /** 从模型列表里挑最合适的：生成优先 qwen3.5，向量优先 bge-m3 */
  static pickModels(models: string[]): string[] {
    let chat: string = LocalModelClient.chatModel();
    let embed: string = LocalModelClient.embedModel();
    for (const m of models) {
      const low: string = m.toLowerCase();
      if (low.indexOf('qwen3.5') >= 0 || low.indexOf('qwen3') >= 0) {
        chat = m;
        break;
      }
    }
    for (const m of models) {
      if (m.toLowerCase().indexOf('bge-m3') >= 0) {
        embed = m;
        break;
      }
    }
    return [chat, embed];
  }

  static async chat(messages: ChatMessage[], temperature: number = 0.3): Promise<string> {
    const body: LocalChatBody = {
      model: LocalModelClient.chatModel(),
      messages: messages,
      temperature: temperature,
      max_tokens: 4096,
      stream: false
    };
    try {
      const res: string = await LocalModelClient.post(
        `${LocalModelClient.base()}/chat/completions`, JSON.stringify(body));
      const obj: LocalChatResp = JSON.parse(res) as LocalChatResp;
      const choices: LocalChoice[] = obj.choices ?? [];
      if (choices.length > 0 && choices[0].message !== undefined) {
        return choices[0].message.content ?? '';
      }
    } catch (e) {
      console.error(`[LocalModel] openai chat failed, try native: ${JSON.stringify(e)}`);
    }
    // Ollama 原生
    const native: NativeChatBody = {
      model: LocalModelClient.chatModel(),
      messages: messages,
      stream: false
    };
    const res2: string = await LocalModelClient.post(
      `${LocalModelClient.root()}/api/chat`, JSON.stringify(native));
    const obj2: OllamaChatResp = JSON.parse(res2) as OllamaChatResp;
    return obj2.message !== undefined ? (obj2.message.content ?? '') : '';
  }

  /** 批量向量化（BGE-M3） */
  static async embed(texts: string[]): Promise<number[][]> {
    if (texts.length === 0) {
      return [];
    }
    const body: EmbeddingBody = {
      model: LocalModelClient.embedModel(),
      input: texts
    };
    try {
      const res: string = await LocalModelClient.post(
        `${LocalModelClient.base()}/embeddings`, JSON.stringify(body));
      const obj: EmbeddingResp = JSON.parse(res) as EmbeddingResp;
      const out: number[][] = [];
      for (const d of (obj.data ?? [])) {
        out.push(d.embedding ?? []);
      }
      if (out.length === texts.length) {
        return out;
      }
    } catch (e) {
      console.error(`[LocalModel] openai embed failed, try native: ${JSON.stringify(e)}`);
    }
    // Ollama 原生逐条
    const out: number[][] = [];
    for (const t of texts) {
      const body2: OllamaEmbedBody = { model: LocalModelClient.embedModel(), prompt: t };
      const raw: string = await LocalModelClient.post(
        `${LocalModelClient.root()}/api/embeddings`, JSON.stringify(body2));
      const obj: OllamaEmbedResp = JSON.parse(raw) as OllamaEmbedResp;
      out.push(obj.embedding ?? []);
    }
    return out;
  }

  /** 返回原始 HTTP 状态与响应体，用于定位白名单/端口/路径问题 */
  static async diagnose(): Promise<string> {
    const req = http.createHttp();
    try {
      const res = await req.request(`${LocalModelClient.root()}/api/tags`, {
        method: http.RequestMethod.GET,
        expectDataType: http.HttpDataType.STRING,
        connectTimeout: 2500,
        readTimeout: 5000
      });
      return `HTTP ${res.responseCode}：${String(res.result).substring(0, 220)}`;
    } catch (e) {
      return `连接失败：${JSON.stringify(e)}`;
    } finally {
      req.destroy();
    }
  }

  static resetProbe(): void {
    LocalModelClient.probeCache = null;
    LocalModelClient.probeAt = 0;
    LocalModelClient.probeKey = '';
  }
}
