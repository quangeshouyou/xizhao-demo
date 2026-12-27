// 画面理解：把会议现场照片交给可配置的视觉理解 API，识别动作/手势、会场环境、标语等。
// 无自建服务端：HAP 直连第三方 OpenAI 兼容视觉接口（base 填完整 chat/completions 地址）。
import { http } from '@kit.NetworkKit';
import { ApiConfig } from '../adapters/ApiConfig';

interface VisionTextPart {
  type: string;
  text: string;
}

interface VisionImageUrl {
  url: string;
}

interface VisionImagePart {
  type: string;
  image_url: VisionImageUrl;
}

interface VisionMessage {
  role: string;
  content: Object[];
}

interface VisionBody {
  model: string;
  messages: VisionMessage[];
  max_tokens: number;
  temperature: number;
}

interface MsgContent {
  content?: string;
}

interface MsgChoice {
  message?: MsgContent;
}

interface VisionResponse {
  choices?: MsgChoice[];
}

export class SceneUnderstanding {
  static available(): boolean {
    const c = ApiConfig.getInstance().get();
    return c.visionConfigured || c.deepseekConfigured;
  }

  private static endpoint(base: string): string {
    const b: string = base.replace(/\/+$/, '');
    return b.endsWith('/chat/completions') ? b : `${b}/chat/completions`;
  }

  /** 输入 JPEG 的 base64，返回一段场景/动作/标语描述；失败返回空串 */
  static async analyze(jpegBase64: string): Promise<string> {
    const cfg = ApiConfig.getInstance().get();
    let url: string = '';
    let key: string = '';
    let model: string = '';
    if (cfg.visionConfigured) {
      url = cfg.visionBase;
      key = cfg.visionKey;
      model = cfg.visionModel.length > 0 ? cfg.visionModel : 'deepseek-flash';
    } else if (cfg.deepseekConfigured) {
      url = SceneUnderstanding.endpoint(cfg.deepseekBase);
      key = cfg.deepseekKey;
      model = 'deepseek-flash';
    } else {
      return '';
    }
    const prompt: string =
      '分析这张会议现场照片，输出四点：1)人物动作或手势 2)会场环境与布置 3)标语或展板文字 4)与会议主题相关的线索。' +
      '简体中文，80字以内，分号分隔，不要臆测不存在的信息。';
    const textPart: VisionTextPart = { type: 'text', text: prompt };
    const imagePart: VisionImagePart = {
      type: 'image_url',
      image_url: { url: `data:image/jpeg;base64,${jpegBase64}` }
    };
    const content: Object[] = [textPart, imagePart];
    const msg: VisionMessage = { role: 'user', content: content };
    const body: VisionBody = {
      model: model,
      messages: [msg],
      max_tokens: 400,
      temperature: 0.2
    };
    const req = http.createHttp();
    try {
      const res = await req.request(url, {
        method: http.RequestMethod.POST,
        header: {
          'Content-Type': 'application/json',
          'Authorization': `Bearer ${key}`
        },
        extraData: JSON.stringify(body),
        expectDataType: http.HttpDataType.STRING,
        connectTimeout: 15000,
        readTimeout: 60000
      });
      if (res.responseCode !== 200) {
        return '';
      }
      const obj: VisionResponse = JSON.parse(res.result as string) as VisionResponse;
      const choices: MsgChoice[] | undefined = obj.choices;
      if (choices === undefined || choices.length === 0) {
        return '';
      }
      const m: MsgContent | undefined = choices[0].message;
      return m !== undefined ? (m.content ?? '') : '';
    } catch (e) {
      console.error(`[SceneUnderstanding] error: ${JSON.stringify(e)}`);
      return '';
    } finally {
      req.destroy();
    }
  }
}
