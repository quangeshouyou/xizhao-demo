// 语音：连接犀照后自动取得 API 配置，手机直连豆包 flash ASR（非经后端中转）；
// 未配置豆包时兼容直连 ASR 端点。TTS 走兼容端点。
import { http } from '@kit.NetworkKit';
import { util } from '@kit.ArkTS';
import { ApiConfig } from '../adapters/ApiConfig';
import { FileUtil } from '../common/FileUtil';

interface AsrResp {
  text?: string;
  duration_ms?: number;
}

interface FlashAsrAudio {
  format: string;
  data: string;
}

interface FlashAsrRequest {
  model_name: string;
  enable_itn: boolean;
  show_utterances: boolean;
}

interface FlashAsrUser {
  uid: string;
}

interface FlashAsrBody {
  user: FlashAsrUser;
  audio: FlashAsrAudio;
  request: FlashAsrRequest;
}

interface FlashAsrResult {
  text?: string;
}

interface FlashAsrHeader {
  code?: number;
  message?: string;
}

interface FlashAsrResp {
  result?: FlashAsrResult;
  text?: string;
  header?: FlashAsrHeader;
  message?: string;
}

function randomHex(n: number): string {
  let s: string = '';
  for (let i = 0; i < n; i++) {
    s += Math.floor(Math.random() * 16).toString(16);
  }
  return s;
}

interface TtsBody {
  text: string;
  voice_id: string;
  format: string;
  filter_markdown: boolean;
}

export class DeepSeekSpeech {
  static available(): boolean {
    return ApiConfig.getInstance().get().deepseekConfigured;
  }

  private static root(): string {
    let b: string = ApiConfig.getInstance().get().deepseekBase.replace(/\/+$/, '');
    if (b.endsWith('/v1')) {
      b = b.substring(0, b.length - 3);
    }
    return b;
  }

  private static key(): string {
    return ApiConfig.getInstance().get().deepseekKey;
  }

  /** 整段 WAV（16k/单声道/16bit）→ 文本：豆包 flash 直连优先 */
  static async transcribe(wav: ArrayBuffer): Promise<string> {
    const cfg = ApiConfig.getInstance().get();
    if (cfg.doubaoConfigured && cfg.doubaoKey.length > 0 && cfg.asrUrl.length > 0) {
      return DeepSeekSpeech.transcribeDoubaoFlash(wav);
    }
    const boundary: string = `----yixiang${Date.now()}`;
    const enc: util.TextEncoder = new util.TextEncoder();
    const head: Uint8Array = enc.encodeInto(
      `--${boundary}\r\nContent-Disposition: form-data; name="file"; filename="chunk.wav"\r\nContent-Type: audio/wav\r\n\r\n`);
    const tail: Uint8Array = enc.encodeInto(`\r\n--${boundary}--\r\n`);
    const body: Uint8Array = new Uint8Array(head.length + wav.byteLength + tail.length);
    body.set(head, 0);
    body.set(new Uint8Array(wav), head.length);
    body.set(tail, head.length + wav.byteLength);
    const ab: ArrayBuffer = new ArrayBuffer(body.length);
    new Uint8Array(ab).set(body);

    const req = http.createHttp();
    try {
      const res = await req.request(`${DeepSeekSpeech.root()}/v1/tools/asr`, {
        method: http.RequestMethod.POST,
        header: {
          'Content-Type': `multipart/form-data; boundary=${boundary}`,
          'Authorization': `Bearer ${DeepSeekSpeech.key()}`
        },
        extraData: ab,
        expectDataType: http.HttpDataType.STRING,
        connectTimeout: 8000,
        readTimeout: 60000
      });
      if (res.responseCode !== 200) {
        throw new Error(`DEEPSEEK_ASR_HTTP_${res.responseCode}`);
      }
      const obj: AsrResp = JSON.parse(res.result as string) as AsrResp;
      return (obj.text ?? '').trim();
    } finally {
      req.destroy();
    }
  }

  /** 豆包大模型录音文件识别 flash（直连 openspeech）。 */
  private static async transcribeDoubaoFlash(wav: ArrayBuffer): Promise<string> {
    const cfg = ApiConfig.getInstance().get();
    const b64: string = new util.Base64Helper().encodeToStringSync(new Uint8Array(wav));
    const body: FlashAsrBody = {
      user: { uid: cfg.doubaoAppId.length > 0 ? cfg.doubaoAppId : 'wenjian' },
      audio: { format: 'wav', data: b64 },
      request: { model_name: 'bigmodel', enable_itn: true, show_utterances: true }
    };
    const req = http.createHttp();
    const headers: Record<string, string> = {
      'Content-Type': 'application/json',
      'X-Api-Resource-Id': cfg.asrResourceId,
      'X-Api-Request-Id': randomHex(32),
      'X-Api-Sequence': '-1'
    };
    if (cfg.doubaoAppId.length > 0) {
      // appid + token 鉴权头（与火山官方 flash 文档一致）
      headers['X-Api-App-Key'] = cfg.doubaoAppId;
      headers['X-Api-Access-Key'] = cfg.doubaoKey;
    } else {
      headers['X-Api-Key'] = cfg.doubaoKey;
    }
    try {
      const res = await req.request(cfg.asrUrl, {
        method: http.RequestMethod.POST,
        header: headers,
        extraData: JSON.stringify(body),
        expectDataType: http.HttpDataType.STRING,
        connectTimeout: 8000,
        readTimeout: 60000
      });
      if (res.responseCode !== 200) {
        throw new Error(`DOUBAO_ASR_HTTP_${res.responseCode}`);
      }
      const obj: FlashAsrResp = JSON.parse(res.result as string) as FlashAsrResp;
      // 火山 flash 接口失败时仍可能返回 HTTP 200，需检查响应头业务码（0/20000000 为成功）
      if (obj.header !== undefined && obj.header !== null && typeof obj.header.code === 'number') {
        const hc: number = obj.header.code as number;
        if (hc !== 0 && hc !== 20000000) {
          const hm: string = obj.header.message !== undefined ? obj.header.message : '';
          throw new Error(`DOUBAO_ASR_${hc}${hm.length > 0 ? ': ' + hm : ''}`);
        }
      }
      const text: string = (obj.result !== undefined && obj.result.text !== undefined)
        ? obj.result.text : (obj.text ?? '');
      // 静音/无可识别语音时返回空串，由上层跳过，不当作故障
      return text.trim();
    } finally {
      req.destroy();
    }
  }

  /** 已停用语音合成：仅保留签名以兼容旧引用，调用即返回明确错误。
   *  所有语音输出统一由豆包 Seeduplex 3.0 全双工实时语音（DuplexRealtimeVoice）负责。 */
  static async synthesize(text: string, voiceId: string, outputName: string): Promise<string> {
    throw new Error('语音合成已停用：请使用全双工实时语音（DuplexRealtimeVoice）');
  }
}
