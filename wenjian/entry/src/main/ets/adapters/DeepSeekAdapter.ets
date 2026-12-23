// DeepSeek 适配层：工具调用 / 意图解析 / 结构化输出（用户指定）。
// 严格类型化：所有请求体与响应体使用显式接口，符合 ArkTS 静态检查。
import { http } from '@kit.NetworkKit';
import { ApiConfig } from './ApiConfig';

function sleep(ms: number): Promise<void> {
  return new Promise<void>((resolve: () => void): void => {
    setTimeout(resolve, ms);
  });
}

function errText(e: Object): string {
  if (e instanceof Error) {
    return e.message.length > 0 ? e.message : e.name;
  }
  if (typeof e === 'string') {
    return e as string;
  }
  try {
    return JSON.stringify(e);
  } catch (err) {
    return 'unknown error';
  }
}

export interface ToolFunctionDef {
  name: string;
  description: string;
  parameters: Object;
}

export interface ToolDefinition {
  type: string;
  function: ToolFunctionDef;
}

export interface ToolCall {
  id: string;
  name: string;
  arguments: string;
}

export interface ToolCallResult {
  content: string;
  toolCalls: ToolCall[];
  reasoning: string;
  usageTokens: number;
}

export interface ChatMessage {
  role: 'system' | 'user' | 'assistant' | 'tool';
  content: string;
  name?: string;
  tool_call_id?: string;
}

interface ResponseFormat {
  type: string;
}

interface ChatBody {
  model: string;
  messages: ChatMessage[];
  tools?: ToolDefinition[];
  tool_choice?: string;
  response_format?: ResponseFormat;
  stream: boolean;
  temperature: number;
  max_tokens: number;
}

interface RawToolFunction {
  name?: string;
  arguments?: string;
}

interface RawToolCall {
  id?: string;
  function?: RawToolFunction;
}

interface RawMessage {
  content?: string;
  reasoning_content?: string;
  tool_calls?: RawToolCall[];
}

interface RawChoice {
  message?: RawMessage;
}

interface RawUsage {
  total_tokens?: number;
}

interface ChatResponse {
  choices?: RawChoice[];
  usage?: RawUsage;
}

export class DeepSeekAdapter {
  private static instance: DeepSeekAdapter = new DeepSeekAdapter();

  static getInstance(): DeepSeekAdapter {
    return DeepSeekAdapter.instance;
  }

  private base(): string {
    return ApiConfig.getInstance().get().deepseekBase;
  }

  private key(): string {
    return ApiConfig.getInstance().get().deepseekKey;
  }

  available(): boolean {
    return ApiConfig.getInstance().get().deepseekConfigured;
  }

  /** 默认模型优先读配置（犀照同步的 ds.model），未配置回退 deepseek-chat */
  private defaultModel(): string {
    const m: string = ApiConfig.getInstance().get().deepseekModel;
    return m.length > 0 ? m : 'deepseek-chat';
  }

  /** Function Calling：工具调用入口 */
  async chatWithTools(messages: ChatMessage[], tools: ToolDefinition[], model?: string): Promise<ToolCallResult> {
    const useModel: string = model !== undefined && model.length > 0 ? model : this.defaultModel();
    const body: ChatBody = {
      model: useModel,
      messages: messages,
      tools: tools,
      tool_choice: 'auto',
      stream: false,
      temperature: 0.3,
      max_tokens: 8192
    };
    const res: string = await this.request('/chat/completions', body);
    return this.parseToolResult(res);
  }

  /** JSON Output：结构化输出入口（用于分镜、摘要、意图） */
  async chatJson<T>(messages: ChatMessage[], schemaDesc: string, model?: string): Promise<T | null> {
    const sys: ChatMessage = {
      role: 'system',
      content: `严格按 JSON 输出，不要输出任何解释性文字。不要编造原文不存在的信息。输出必须符合：${schemaDesc}`
    };
    const all: ChatMessage[] = [sys].concat(messages);
    const body: ChatBody = {
      model: model !== undefined && model.length > 0 ? model : this.defaultModel(),
      messages: all,
      response_format: { type: 'json_object' },
      stream: false,
      temperature: 0.2,
      max_tokens: 8192
    };
    const res: string = await this.request('/chat/completions', body);
    const content: string = this.extractContent(res);
    if (content.length === 0) {
      return null;
    }
    try {
      return JSON.parse(content) as T;
    } catch (e) {
      console.error(`[DeepSeek] JSON parse error: ${JSON.stringify(e)}`);
      return null;
    }
  }

  /** 普通对话（摘要推理、问答） */
  async chat(messages: ChatMessage[], model?: string): Promise<string> {
    const body: ChatBody = {
      model: model !== undefined && model.length > 0 ? model : this.defaultModel(),
      messages: messages,
      stream: false,
      temperature: 0.3,
      max_tokens: 8192
    };
    const res: string = await this.request('/chat/completions', body);
    return this.extractContent(res);
  }

  private async request(path: string, body: ChatBody): Promise<string> {
    if (!this.available()) {
      throw new Error('DEEPSEEK_NOT_CONFIGURED');
    }
    const attempts: number = 4;
    let lastErr: string = '';
    for (let attempt: number = 0; attempt < attempts; attempt++) {
      const httpRequest = http.createHttp();
      let nonRetryable: Error | null = null;
      try {
        const response = await httpRequest.request(
          this.base() + path,
          {
            method: http.RequestMethod.POST,
            header: {
              'Content-Type': 'application/json',
              'Authorization': `Bearer ${this.key()}`
            },
            extraData: JSON.stringify(body),
            expectDataType: http.HttpDataType.STRING,
            connectTimeout: 15000,
            readTimeout: 60000
          }
        );
        if (response.responseCode === 200) {
          return response.result as string;
        }
        const code: number = response.responseCode;
        const snippet: string = typeof response.result === 'string'
          ? (response.result as string).substring(0, 200) : '';
        // 429 与 5xx 属于可重试错误：按退避重试；其余 4xx 立即失败
        if (code !== 429 && code < 500) {
          nonRetryable = new Error(`DEEPSEEK_HTTP_${code}: ${snippet}`);
        } else {
          lastErr = `DEEPSEEK_HTTP_${code}: ${snippet}`;
        }
      } catch (e) {
        lastErr = errText(e as Object);
      } finally {
        httpRequest.destroy();
      }
      if (nonRetryable !== null) {
        throw nonRetryable;
      }
      if (attempt < attempts - 1) {
        const backoff: number = 500 * Math.pow(2, attempt) + Math.floor(Math.random() * 250);
        await sleep(backoff);
      }
    }
    throw new Error(`DEEPSEEK_RETRY_EXHAUSTED: ${lastErr}`);
  }

  private extractContent(resJson: string): string {
    try {
      const obj: ChatResponse = JSON.parse(resJson) as ChatResponse;
      const choices: RawChoice[] | undefined = obj.choices;
      if (choices === undefined || choices.length === 0) {
        return '';
      }
      const message: RawMessage | undefined = choices[0].message;
      if (message === undefined) {
        return '';
      }
      return message.content ?? '';
    } catch (e) {
      console.error(`[DeepSeek] extract error: ${JSON.stringify(e)}`);
      return '';
    }
  }

  private parseToolResult(resJson: string): ToolCallResult {
    const result: ToolCallResult = { content: '', toolCalls: [], reasoning: '', usageTokens: 0 };
    try {
      const obj: ChatResponse = JSON.parse(resJson) as ChatResponse;
      const choices: RawChoice[] | undefined = obj.choices;
      if (choices !== undefined && choices.length > 0) {
        const message: RawMessage | undefined = choices[0].message;
        if (message !== undefined) {
          result.content = message.content ?? '';
          result.reasoning = message.reasoning_content ?? '';
          const calls: RawToolCall[] | undefined = message.tool_calls;
          if (calls !== undefined) {
            for (const c of calls) {
              const fn: RawToolFunction | undefined = c.function;
              const call: ToolCall = {
                id: c.id ?? '',
                name: fn !== undefined ? (fn.name ?? '') : '',
                arguments: fn !== undefined ? (fn.arguments ?? '{}') : '{}'
              };
              result.toolCalls.push(call);
            }
          }
        }
      }
      const usage: RawUsage | undefined = obj.usage;
      if (usage !== undefined) {
        result.usageTokens = usage.total_tokens ?? 0;
      }
    } catch (e) {
      console.error(`[DeepSeek] parse error: ${JSON.stringify(e)}`);
    }
    return result;
  }
}
