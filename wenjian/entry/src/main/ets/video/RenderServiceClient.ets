// 第三方视频生成 API 客户端（HAP 直连，无自建服务端）。
// 说明：Remotion / Node 无法运行在 HAP 内，也不是本项目的服务端；此处对接的是
// 可配置的第三方视频生成 API。HAP 提交 Storyboard 与工程源码、轮询状态、拿回可播放 mp4 URL。
// 契约（可在第三方 API 侧适配）：
//   POST {base}/render   body: {storyboard, projectSource, width, height, fps}  -> {jobId}
//   GET  {base}/render/{jobId} -> {status: queued|rendering|done|failed, videoUrl, error}
import { http } from '@kit.NetworkKit';
import { Storyboard } from '../data/Models';
import { ApiConfig } from '../adapters/ApiConfig';

interface HttpHeaders {
  'Content-Type'?: string;
  'Authorization'?: string;
}

function delay(ms: number): Promise<void> {
  return new Promise<void>((resolve: () => void): void => {
    setTimeout(resolve, ms);
  });
}

function trimSlash(url: string): string {
  let end: number = url.length;
  while (end > 0 && url.charAt(end - 1) === '/') {
    end--;
  }
  return url.substring(0, end);
}

export class RenderServiceClient {
  available(): boolean {
    return ApiConfig.getInstance().get().renderConfigured;
  }

  private base(): string {
    return trimSlash(ApiConfig.getInstance().get().renderServiceUrl);
  }

  async submit(storyboard: Storyboard, projectSource: string): Promise<string> {
    if (!this.available()) {
      throw new Error('RENDER_SERVICE_NOT_CONFIGURED');
    }
    const body: string = JSON.stringify({
      storyboard: storyboard,
      projectSource: projectSource,
      width: 1920,
      height: 1080,
      fps: 30
    });
    const key: string = ApiConfig.getInstance().get().renderApiKey;
    const header: HttpHeaders = key.length > 0
      ? { 'Content-Type': 'application/json', 'Authorization': `Bearer ${key}` }
      : { 'Content-Type': 'application/json' };
    const req = http.createHttp();
    try {
      const res = await req.request(`${this.base()}/render`, {
        method: http.RequestMethod.POST,
        header: header,
        extraData: body,
        expectDataType: http.HttpDataType.STRING,
        connectTimeout: 15000,
        readTimeout: 60000
      });
      if (res.responseCode !== 200 && res.responseCode !== 202) {
        throw new Error(`RENDER_SUBMIT_HTTP_${res.responseCode}`);
      }
      const obj: Record<string, Object> = JSON.parse(res.result as string) as Record<string, Object>;
      const jobId: string = (obj['jobId'] as string) ?? '';
      if (jobId.length === 0) {
        throw new Error('RENDER_NO_JOB_ID');
      }
      return jobId;
    } finally {
      req.destroy();
    }
  }

  /** 轮询直到完成，返回可播放的 mp4 URL */
  async poll(jobId: string, timeoutMs: number = 600000): Promise<string> {
    const deadline: number = Date.now() + timeoutMs;
    const key: string = ApiConfig.getInstance().get().renderApiKey;
    while (Date.now() < deadline) {
      await delay(2000);
      const req = http.createHttp();
      try {
        const header: HttpHeaders = key.length > 0
          ? { 'Authorization': `Bearer ${key}` }
          : {};
        const res = await req.request(`${this.base()}/render/${jobId}`, {
          method: http.RequestMethod.GET,
          header: header,
          expectDataType: http.HttpDataType.STRING,
          connectTimeout: 15000,
          readTimeout: 30000
        });
        if (res.responseCode === 200) {
          const obj: Record<string, Object> = JSON.parse(res.result as string) as Record<string, Object>;
          const status: string = (obj['status'] as string) ?? '';
          if (status === 'done') {
            const url: string = (obj['videoUrl'] as string) ?? '';
            if (url.length === 0) {
              throw new Error('RENDER_NO_URL');
            }
            return url;
          }
          if (status === 'failed') {
            throw new Error(`RENDER_FAILED: ${(obj['error'] as string) ?? ''}`);
          }
        } else if (res.responseCode >= 400 && res.responseCode < 500) {
          // 4xx（如任务不存在/鉴权失败）立即失败，避免无意义轮询 10 分钟
          throw new Error(`RENDER_POLL_HTTP_${res.responseCode}`);
        }
      } finally {
        req.destroy();
      }
    }
    throw new Error('RENDER_TIMEOUT');
  }

  /** 提交并等待完成 */
  async render(storyboard: Storyboard, projectSource: string): Promise<string> {
    const jobId: string = await this.submit(storyboard, projectSource);
    return await this.poll(jobId);
  }
}

export const renderServiceClient: RenderServiceClient = new RenderServiceClient();
