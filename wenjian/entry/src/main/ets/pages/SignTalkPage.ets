// 手语交流页：面向聋哑人 / 听障人士的「3D 数字人手语演示 + 手语识别」辅助沟通。
// 1) 3D 数字人手语演示（本页主区，默认标签页）：
//    本地 ArkWeb 页面 rawfile/signavatar/index.html（three + three-vrm 打包的 avatar3d.js 副本 +
//    AvatarSample_A.vrm 模型 + sign_avatar.js 副本 + 36 词动作模板 + A–Z 拼音字母指语示意手型 + 8202 词词典），
//    真实渲染 3D 二次元数字人，用骨骼姿态接口 setSignPose/clearSign 播放手语动作；
//    文字/语音转写 → 最长匹配分词 → 词动作模板优先；其余词典词按拼音逐字母播放字母指语（示意手型，可扩充，
//    非官方法定手语标准动作）；无拼音/未收录词跳过并提示，不伪造；
//    ArkTS 通过 onInterceptRequest 为页面提供 VRM 字节（规避 ArkWeb resource 页面 fetch CORS 限制），
//    通过 runJavaScript + 轮询 state() 驱动与回传状态（播放中/词进度/完成/错误/跳过）。
// 2) 手语识别 → 文字：保留原本地 ArkWeb 页面 rawfile/signweb/index.html（摄像头 + HandLandmarker +
//    sign_dictionary*.js + 识别模板），识别结果回传本页可编辑；仍可经已有全双工 DuplexRealtimeVoice.commitText 语音说出。
// 3) 语音输入仅使用已有 ASR（SpeechAdapter + MicCapturer）；本页不使用 TTS。
// 页面仅由 Index 全屏浮层打开，所有失败如实中文提示。
import { common } from '@kit.AbilityKit';
import { promptAction } from '@kit.ArkUI';
import { util } from '@kit.ArkTS';
import { BusinessError } from '@kit.BasicServicesKit';
import { webview } from '@kit.ArkWeb';
import { http } from '@kit.NetworkKit';
import { Theme } from '../theme/Theme';
import { PermissionService } from '../common/PermissionService';
import { SpeechAdapter } from '../speech/SpeechAdapter';
import { micCapturer } from '../speech/MicCapturer';
import { RecognitionEvent } from '../data/Models';
import { agentRepo } from '../agent/AgentRepository';
import {
  AgentConfig,
  agentBackendMessage,
  agentErrorMessage,
  agentHttpMessage
} from '../agent/AgentTypes';
import {
  duplexRealtimeVoice,
  DuplexStartResult,
  DuplexVoiceEvent
} from '../speech/DuplexRealtimeVoice';

const DEFAULT_BIG_TEXT: string = '3D 数字人手语演示：输入整句或多句文字（或语音转写）后，点击「3D 整句手语演示（AI 语序）」；也可点「数字人演示手语」做本地分词演示。';
const AVATAR_SPEEDS: number[] = [0.75, 1.0, 1.25, 1.5];
const VRM_RAW_PATH: string = 'signavatar/assets/AvatarSample_A.vrm';
const AI_SOURCE_TAG: string = 'AI 语序';
const LOCAL_SOURCE_TAG: string = '本地分词';
const LOCAL_FALLBACK_SOURCE_TAG: string = '本地分词（未经大模型语序重组）';

/** 3D 数字人页面轮询状态（window.XZSignAvatarMobile.state() 返回的 JSON） */
interface AvatarWebState {
  status: string;
  playing: boolean;
  currentWord: string;
  desc: string;
  index: number;
  total: number;
  text: string;
  speed: number;
  skipped: string[];
  unknown: string[];
  played: string[];
  error: string;
  vrmError: string;
  avatarReady: boolean;
  engineLoaded: boolean;
  dictCount: number;
  builtinCount: number;
  letterCount: number;
  updated: number;
}

/** 本地手语识别网页轮询状态（window.xzSignState 返回的 JSON） */
interface WebState {
  status: string;
  error: string;
  camActive: boolean;
  camStarting: boolean;
  hands: number;
  templates: number;
  dictCount: number;
  phrase: string;
  lastTeach: string;
  lastUpdate: number;
}

interface WebTemplateInfo {
  word: string;
  sampleCount: number;
  category: string;
  pinyin: string;
}

interface WebTemplatesPayload {
  templates: WebTemplateInfo[];
}

interface WebRecognizePayload {
  text: string;
}

/** POST /sign/lang 手语语序条目（犀照后端 R26-A 契约） */
interface SignLangGlossItem {
  word: string;
  source: string;
  type: string;
  emotion: string;
  note: string;
}

/** POST /sign/lang 响应契约（成功时 ok=true，失败时 ok=false 且带 code/message） */
interface SignLangResponse {
  ok: boolean;
  tool: string;
  gloss: SignLangGlossItem[];
  expression: string;
  summary: string;
  word_count: number;
  sign_count: number;
  fingerspell_count: number;
  unsupported: string[];
  warnings: string[];
  code: string;
  message: string;
}

interface SignLangRequestBody {
  text: string;
}

interface SignLangHttpOutcome {
  ok: boolean;
  code: number;
  text: string;
  error: string;
}

/** ArkWeb → ArkTS 的桥接对象（识别页 JS 侧调用 window.xzNative.post(type, payloadJson)） */
class SignWebBridge {
  onPost: (type: string, payload: string) => void = (): void => {};

  post(type: string, payload: string): void {
    this.onPost(type, payload);
  }
}

@Component
export struct SignTalkPage {
  /** 关闭回调：由 Index 浮层传入（返回首页） */
  onClose: () => void = (): void => {};

  @State private tab: number = 0;
  @State private bigText: string = DEFAULT_BIG_TEXT;

  /* ================= 3D 数字人手语演示（ArkWeb 本地页） ================= */
  @State private avatarLoaded: boolean = false;
  @State private avatarReady: boolean = false;
  @State private avatarPlaying: boolean = false;
  @State private avatarStatus: string = '3D 数字人页面未加载';
  @State private avatarWord: string = '';
  @State private avatarDesc: string = '';
  @State private avatarIndex: number = 0;
  @State private avatarTotal: number = 0;
  @State private avatarError: string = '';
  @State private avatarVrmError: string = '';
  @State private avatarSkipped: string = '';
  @State private avatarSpeed: number = 1.0;
  @State private avatarDictCount: number = 0;
  @State private avatarBuiltinCount: number = 0;
  @State private avatarLetterCount: number = 0;
  @State private avatarDiag: string = '';
  /* ================= 全屏舞台（3D 数字人全屏显示） ================= */
  @State private avatarFullscreen: boolean = false;
  @State private pageHeight: number = 800;
  private avatarController: webview.WebviewController = new webview.WebviewController();
  private avatarPollTimer: number = -1;
  private vrmBuffer: ArrayBuffer | null = null;
  private vrmLoading: boolean = false;
  private vrmInfo: string = '';
  @State private avatarInterceptCount: number = 0;
  @State private avatarInterceptTotal: number = 0;
  @State private avatarInfoLine: string = '';

  /* ================= 整句语序（POST /sign/lang → 3D 数字人） ================= */
  @State private aiBusy: boolean = false;
  @State private aiStatus: string = '';
  @State private aiError: string = '';
  @State private aiSourceLabel: string = '';
  @State private aiOriginText: string = '';
  @State private aiGlossText: string = '';
  @State private aiGlossDetail: string = '';
  @State private aiExpressionHint: string = '';
  @State private aiSummary: string = '';
  @State private aiWarnText: string = '';
  @State private aiUnsupportedText: string = '';
  @State private aiFallbackOffered: boolean = false;
  private signLangSeq: number = 0;
  /** 当前 3D 播放来源标签（用于状态栏区分 AI 语序 / 本地分词） */
  @State private avatarSourceTag: string = '';
  /** 手语识别 → 全双工大模型回复后，自动把回复文本送整句手语演示 */
  private autoSignReply: boolean = false;
  private lastAutoSignReply: string = '';

  /* ================= 文字 / 语音输入 ================= */
  @State private inputText: string = '';
  @State private inputHint: string = '输入文字或语音转写后，点击「数字人演示手语」。示例：谢谢 帮助 水 冰箱';
  @State private voiceRunning: boolean = false;
  @State private voiceBusy: boolean = false;
  @State private voiceStatus: string = '语音转写：未开始';
  @State private voiceError: string = '';
  @State private voicePartial: string = '';
  private voiceSession: SpeechAdapter | null = null;
  private voiceOwnsMic: boolean = false;
  private voiceGen: number = 0;

  /* ================= 手语识别（本地网页 + 摄像头） ================= */
  @State private webMounted: boolean = false;
  @State private webLoaded: boolean = false;
  @State private webStatus: string = '手语识别页未加载';
  @State private webError: string = '';
  @State private webDiagnostic: string = '';
  @State private webCamActive: boolean = false;
  @State private webTemplateCount: number = 0;
  @State private webDictCount: number = 0;
  @State private webTemplates: string[] = [];
  @State private recText: string = '';
  @State private recHint: string = '识别到的手语词会回传到此处（可编辑修正）。可先在识别页做一次手势模板校准以提升识别精度；未校准词不猜测。';
  private webController: webview.WebviewController = new webview.WebviewController();
  private bridge: SignWebBridge = new SignWebBridge();
  private pollTimer: number = -1;
  private lastWebPhrase: string = '';
  private pendingSelectWord: string = '';

  /* ================= 全双工语音（非 TTS） ================= */
  @State private duplexRunning: boolean = false;
  @State private duplexBusy: boolean = false;
  @State private duplexStatus: string = '全双工语音：未开启';
  @State private duplexError: string = '';
  @State private duplexReply: string = '';
  @State private duplexPartial: string = '';

  private disposed: boolean = false;
  private scroller: Scroller = new Scroller();

  aboutToAppear(): void {
    this.disposed = false;
    this.bridge.onPost = (type: string, payload: string): void => {
      this.handleBridge(type, payload);
    };
    duplexRealtimeVoice.onEvent((ev: DuplexVoiceEvent): void => {
      this.handleDuplexEvent(ev);
    });
    // 预加载 VRM 模型字节：供 Web.onInterceptRequest 在页面请求时即时返回
    this.preloadVrm();
    // 确保犀照地址与 X-Sync-Token 已从本地配置仓库加载（幂等；Index 已调用时复用初始化 Promise）
    try {
      const ctx: common.UIAbilityContext = getContext(this) as common.UIAbilityContext;
      agentRepo.ensureInit(ctx).catch((e: Object): void => {
        console.error(`[SignTalk] agentRepo init: ${JSON.stringify(e)}`);
      });
    } catch (e) {
      console.error(`[SignTalk] agentRepo init exception: ${JSON.stringify(e)}`);
    }
  }

  aboutToDisappear(): void {
    this.disposed = true;
    this.signLangSeq++;
    this.aiBusy = false;
    this.autoSignReply = false;
    this.stopAvatarPolling();
    if (this.avatarLoaded) {
      this.runAvatarScript('window.XZSignAvatarMobile && window.XZSignAvatarMobile.stop()', 'stopOnExit');
    }
    this.stopPolling();
    if (this.webLoaded) {
      this.callWeb('stopCam', '');
    }
    this.releaseVoice();
    duplexRealtimeVoice.onEvent(null);
    duplexRealtimeVoice.stop();
    this.duplexRunning = false;
    this.duplexBusy = false;
  }

  /* ================= 3D 数字人：VRM 字节供给（onInterceptRequest） ================= */

  private preloadVrm(): void {
    if (this.vrmBuffer !== null || this.vrmLoading) {
      return;
    }
    this.vrmLoading = true;
    try {
      const ctx: common.UIAbilityContext = getContext(this) as common.UIAbilityContext;
      ctx.resourceManager.getRawFileContent(VRM_RAW_PATH, (err: BusinessError, data: Uint8Array): void => {
        this.vrmLoading = false;
        if (err) {
          console.error(`[SignAvatar] 预加载 VRM 失败：${JSON.stringify(err)}`);
          return;
        }
        if (data !== undefined && data !== null && data.byteLength > 0) {
          this.vrmBuffer = data.buffer.slice(data.byteOffset, data.byteOffset + data.byteLength);
          this.vrmInfo = `VRM ${(data.byteLength / 1048576).toFixed(1)}MB`;
          console.info(`[SignAvatar] VRM 预加载完成 ${data.byteLength} bytes`);
        }
      });
    } catch (e) {
      this.vrmLoading = false;
      console.error(`[SignAvatar] 预加载 VRM 异常：${JSON.stringify(e)}`);
    }
  }

  private getVrmBuffer(): ArrayBuffer | null {
    if (this.vrmBuffer !== null) {
      return this.vrmBuffer;
    }
    try {
      const ctx: common.UIAbilityContext = getContext(this) as common.UIAbilityContext;
      const data: Uint8Array = ctx.resourceManager.getRawFileContentSync(VRM_RAW_PATH);
      if (data !== undefined && data !== null && data.byteLength > 0) {
        this.vrmBuffer = data.buffer.slice(data.byteOffset, data.byteOffset + data.byteLength);
        this.vrmInfo = `VRM ${(data.byteLength / 1048576).toFixed(1)}MB`;
        console.info(`[SignAvatar] VRM 同步读取完成 ${data.byteLength} bytes`);
        return this.vrmBuffer;
      }
    } catch (e) {
      console.error(`[SignAvatar] 同步读取 VRM 失败：${JSON.stringify(e)}`);
    }
    return null;
  }

  private interceptAvatarRequest(event: OnInterceptRequestEvent): WebResourceResponse | null {
    try {
      this.avatarInterceptTotal++;
      const url: string = event.request.getRequestUrl();
      if (url.indexOf('AvatarSample_A.vrm') >= 0 || url.indexOf('asset.xz.local') >= 0) {
        const buf: ArrayBuffer | null = this.getVrmBuffer();
        if (buf === null) {
          return null;
        }
        const resp: WebResourceResponse = new WebResourceResponse();
        resp.setResponseData(buf);
        resp.setResponseCode(200);
        resp.setReasonMessage('OK');
        resp.setResponseMimeType('model/gltf-binary');
        const headers: Header[] = [
          { headerKey: 'Access-Control-Allow-Origin', headerValue: '*' },
          { headerKey: 'Access-Control-Allow-Methods', headerValue: 'GET, OPTIONS' },
          { headerKey: 'Access-Control-Allow-Headers', headerValue: '*' },
          { headerKey: 'Cache-Control', headerValue: 'no-store' }
        ];
        resp.setResponseHeader(headers);
        resp.setResponseIsReady(true);
        this.avatarInterceptCount++;
        console.info(`[SignAvatar] 拦截 VRM 请求：${url} → rawfile ${buf.byteLength} bytes`);
        return resp;
      }
    } catch (e) {
      console.error(`[SignAvatar] onInterceptRequest 异常：${JSON.stringify(e)}`);
    }
    return null;
  }

  /* ================= 3D 数字人：轮询与驱动 ================= */

  private parseAvatarState(result: string): AvatarWebState | null {
    if (result === undefined || result === null) {
      return null;
    }
    let s: string = result.trim();
    if (s.length === 0) {
      return null;
    }
    if (s.charAt(0) === '"') {
      try {
        s = JSON.parse(s) as string;
      } catch (e) {
        return null;
      }
    }
    if (s.length === 0 || s.charAt(0) !== '{') {
      return null;
    }
    try {
      return JSON.parse(s) as AvatarWebState;
    } catch (e) {
      return null;
    }
  }

  private startAvatarPolling(): void {
    this.stopAvatarPolling();
    this.avatarPollTimer = setInterval((): void => {
      this.pollAvatarState();
    }, 350);
    this.pollAvatarState();
  }

  private stopAvatarPolling(): void {
    if (this.avatarPollTimer >= 0) {
      clearInterval(this.avatarPollTimer);
      this.avatarPollTimer = -1;
    }
  }

  private pollAvatarState(): void {
    if (this.disposed || !this.avatarLoaded) {
      return;
    }
    try {
      this.avatarController.runJavaScript('window.XZSignAvatarMobile ? window.XZSignAvatarMobile.state() : ""',
        (err: BusinessError, result: string): void => {
          if (this.disposed || err) {
            return;
          }
          const st: AvatarWebState | null = this.parseAvatarState(result);
          if (st === null) {
            return;
          }
          this.applyAvatarState(st);
          if (!this.avatarReady) {
            this.pollAvatarInfo();
          }
        });
    } catch (e) {
      console.error(`[SignAvatar] pollAvatarState: ${JSON.stringify(e)}`);
    }
  }

  private pollAvatarInfo(): void {
    try {
      this.avatarController.runJavaScript('window.XZSignAvatarMobile ? window.XZSignAvatarMobile.info() : ""',
        (err: BusinessError, result: string): void => {
          if (this.disposed || err) {
            return;
          }
          let s: string = result !== undefined && result !== null ? result.trim() : '';
          if (s.length === 0) {
            return;
          }
          if (s.charAt(0) === '"') {
            try {
              s = JSON.parse(s) as string;
            } catch (e) {
              return;
            }
          }
          if (s.length > 0 && s.charAt(0) === '{') {
            const line: string = s.length > 420 ? s.substring(0, 420) : s;
            this.avatarInfoLine = line;
          }
        });
    } catch (e) {
      console.error(`[SignAvatar] pollAvatarInfo: ${JSON.stringify(e)}`);
    }
  }

  private applyAvatarState(st: AvatarWebState): void {
    this.avatarReady = st.avatarReady === true;
    this.avatarPlaying = st.playing === true;
    const word: string = st.currentWord !== undefined && st.currentWord !== null ? st.currentWord : '';
    const desc: string = st.desc !== undefined && st.desc !== null ? st.desc : '';
    const idx: number = st.index !== undefined ? st.index : 0;
    const total: number = st.total !== undefined ? st.total : 0;
    const skippedArr: string[] = st.skipped !== undefined && st.skipped !== null ? st.skipped : [];
    const skippedStr: string = skippedArr.join('、');
    const curErr: string = st.error !== undefined && st.error !== null ? st.error : '';
    const vrmErr: string = st.vrmError !== undefined && st.vrmError !== null ? st.vrmError : '';
    const status: string = st.status !== undefined && st.status !== null ? st.status : '';
    if (st.dictCount !== undefined) {
      this.avatarDictCount = st.dictCount;
    }
    if (st.builtinCount !== undefined) {
      this.avatarBuiltinCount = st.builtinCount;
    }
    if (st.letterCount !== undefined) {
      this.avatarLetterCount = st.letterCount;
    }
    if (st.speed !== undefined && st.speed > 0) {
      const sp: number = st.speed;
      if (Math.abs(sp - this.avatarSpeed) > 0.001) {
        this.avatarSpeed = sp;
      }
    }
    this.avatarWord = word;
    this.avatarDesc = desc;
    this.avatarIndex = idx;
    this.avatarTotal = total;
    this.avatarSkipped = skippedStr;
    this.avatarVrmError = vrmErr.length > 0 ? `3D 模型加载失败：${vrmErr}` : '';
    if (curErr.length > 0) {
      this.avatarError = curErr;
    } else if (status !== 'error') {
      this.avatarError = '';
    }
    const srcTag: string = this.avatarSourceTag.length > 0 ? `${this.avatarSourceTag} · ` : '';
    if (status === 'loading') {
      this.avatarStatus = '3D 数字人模型加载中…';
    } else if (status === 'ready') {
      this.avatarStatus = '数字人就绪，可开始演示';
    } else if (status === 'playing') {
      const w: string = word.length > 0 ? word : '…';
      this.avatarStatus = `${srcTag}正在演示：${w}（${idx}/${total}）`;
    } else if (status === 'done') {
      this.avatarStatus = skippedStr.length > 0 ? `${srcTag}演示完成（已跳过：${skippedStr}）` : `${srcTag}演示完成`;
    } else if (status === 'error') {
      this.avatarStatus = `${srcTag}演示出错`;
    } else {
      this.avatarStatus = '3D 数字人状态未知';
    }
    // AI 语音序播放的真实进度/完成/跳过/错误回传到 AI 面板
    if (this.avatarSourceTag === AI_SOURCE_TAG) {
      if (status === 'playing') {
        this.aiStatus = `3D 播放中：${word.length > 0 ? word : '…'}（${idx}/${total}）`;
      } else if (status === 'done') {
        this.aiStatus = skippedStr.length > 0 ? `3D 演示完成（已跳过：${skippedStr}）` : '3D 演示完成';
      } else if (status === 'error') {
        this.aiStatus = '3D 演示出错';
        if (curErr.length > 0) {
          this.aiError = curErr;
        }
      }
    }
    if (status === 'playing' && word.length > 0) {
      this.bigText = word;
    } else if (status === 'done' && st.text !== undefined && st.text.length > 0) {
      if (this.avatarSourceTag === AI_SOURCE_TAG && this.aiOriginText.length > 0) {
        // AI 语序播放完成后大字区保留原句；手语语序在 AI 面板显示
        this.bigText = this.aiOriginText;
      } else {
        this.bigText = st.text;
      }
    }
  }

  private runAvatarScript(script: string, tag: string): void {
    if (!this.avatarLoaded) {
      return;
    }
    try {
      this.avatarController.runJavaScript(script, (err: BusinessError, result: string): void => {
        if (err) {
          console.error(`[SignAvatar] ${tag} err: ${JSON.stringify(err)}`);
          return;
        }
        const r: string = result !== undefined && result !== null ? result : '';
        if (r.length > 0 && r !== 'started' && r !== 'stopped' && r !== 'ok') {
          console.warn(`[SignAvatar] ${tag} result: ${r}`);
        }
      });
    } catch (e) {
      console.error(`[SignAvatar] ${tag} exception: ${JSON.stringify(e)}`);
    }
  }

  private startAvatarDemo(): void {
    const raw: string = this.inputText.trim();
    if (raw.length === 0) {
      promptAction.showToast({ message: '请先输入或语音转写要演示的文字' });
      return;
    }
    if (!this.avatarLoaded) {
      promptAction.showToast({ message: '3D 数字人页面尚未加载完成，请稍候' });
      return;
    }
    if (!this.avatarReady) {
      promptAction.showToast({ message: '3D 数字人尚未就绪（模型加载中或 WebGL 不可用）' });
      return;
    }
    if (this.voiceRunning) {
      this.stopVoice();
    }
    this.avatarSourceTag = LOCAL_SOURCE_TAG;
    const textJson: string = JSON.stringify(raw);
    const script: string = `(function(){try{if(!window.XZSignAvatarMobile)return 'missing';`
      + `window.XZSignAvatarMobile.playText(${textJson},{speed:${this.avatarSpeed}});return 'started';}`
      + `catch(e){return 'error:'+String(e&&e.message||e);}})()`;
    this.avatarError = '';
    this.avatarSkipped = '';
    this.bigText = raw;
    this.inputHint = `本地分词演示（未经大模型语序重组）：${raw}`;
    this.runAvatarScript(script, 'playText');
  }

  private stopAvatarDemo(): void {
    this.signLangSeq++;
    if (this.aiBusy) {
      this.aiBusy = false;
      this.aiStatus = '已取消 AI 语序请求';
    }
    if (!this.avatarLoaded) {
      promptAction.showToast({ message: '3D 数字人页面尚未加载' });
      return;
    }
    const script: string = `(function(){try{window.XZSignAvatarMobile&&window.XZSignAvatarMobile.stop();return 'stopped';}`
      + `catch(e){return 'error:'+String(e&&e.message||e);}})()`;
    this.runAvatarScript(script, 'stop');
    this.inputHint = '已请求停止演示';
  }

  private cycleAvatarSpeed(): void {
    let idx: number = 0;
    for (let i: number = 0; i < AVATAR_SPEEDS.length; i++) {
      if (Math.abs(AVATAR_SPEEDS[i] - this.avatarSpeed) < 0.001) {
        idx = i;
        break;
      }
    }
    const next: number = AVATAR_SPEEDS[(idx + 1) % AVATAR_SPEEDS.length];
    this.avatarSpeed = next;
    if (this.avatarLoaded) {
      const script: string = `(function(){try{return window.XZSignAvatarMobile?String(window.XZSignAvatarMobile.setSpeed(${next})):'0';}`
        + `catch(e){return 'error';}})()`;
      this.runAvatarScript(script, 'setSpeed');
    }
    promptAction.showToast({ message: `演示语速：${next}x` });
  }

  /** 常规布局下 3D 舞台高度：约占页面高度一半以上（至少 320vp、最多 660vp），保证形象够大 */
  private stageHeight(): number {
    const h: number = Math.round(this.pageHeight * 0.56);
    return h < 320 ? 320 : (h > 660 ? 660 : h);
  }

  /** 切换 3D 数字人全屏/还原：全屏时隐藏其余面板并通知页面内隐藏状态条/字幕（由悬浮层接管） */
  private setAvatarFullscreen(on: boolean): void {
    if (this.avatarFullscreen === on) {
      return;
    }
    if (on && this.tab !== 0) {
      this.switchTab(0);
    }
    this.avatarFullscreen = on;
    const fs: string = on ? 'true' : 'false';
    this.runAvatarScript(`window.XZSignAvatarMobile && window.XZSignAvatarMobile.setFullscreen(${fs})`, 'setFullscreen');
  }

  /** 全屏时重播当前内容：AI 语序结果按原 gloss 重播，否则用当前输入/大字文本做本地分词演示（如实标注） */
  private replayCurrentDemo(): void {
    if (!this.avatarLoaded || !this.avatarReady) {
      promptAction.showToast({ message: '3D 数字人尚未就绪，请稍候重试' });
      return;
    }
    if (this.avatarSourceTag === AI_SOURCE_TAG && this.aiGlossText.trim().length > 0) {
      this.startAiAvatarPlay(this.aiGlossText.trim(), this.aiOriginText.length > 0 ? this.aiOriginText : this.bigText);
      return;
    }
    const raw: string = this.inputText.trim().length > 0 ? this.inputText.trim() : this.bigText.trim();
    if (raw.length === 0) {
      promptAction.showToast({ message: '暂无可重播的手语内容，请先输入文字' });
      return;
    }
    if (this.voiceRunning) {
      this.stopVoice();
    }
    this.avatarSourceTag = LOCAL_SOURCE_TAG;
    const textJson: string = JSON.stringify(raw);
    const script: string = `(function(){try{if(!window.XZSignAvatarMobile)return 'missing';`
      + `window.XZSignAvatarMobile.playText(${textJson},{speed:${this.avatarSpeed}});return 'started';}`
      + `catch(e){return 'error:'+String(e&&e.message||e);}})()`;
    this.avatarError = '';
    this.avatarSkipped = '';
    this.bigText = raw;
    this.inputHint = `本地分词演示（未经大模型语序重组）：${raw}`;
    this.runAvatarScript(script, 'playTextReplay');
  }

  /* ================= 整句手语语序（POST /sign/lang → 3D 数字人） ================= */

  private signTypeLabel(t: string): string {
    const k: string = t.trim().toLowerCase();
    if (k === 'sign') {
      return '手语词';
    }
    if (k === 'fingerspell') {
      return '指语';
    }
    if (k === 'number') {
      return '数字';
    }
    if (k === 'name') {
      return '专名';
    }
    if (k === 'unknown') {
      return '未知';
    }
    return t.length > 0 ? t : '手语词';
  }

  private emotionLabel(e: string): string {
    const k: string = e.trim().toLowerCase();
    if (k === 'question') {
      return '疑问';
    }
    if (k === 'negation') {
      return '否定';
    }
    if (k === 'emphasis') {
      return '强调';
    }
    if (k === 'neutral' || k.length === 0) {
      return '';
    }
    return e;
  }

  private expressionHint(e: string): string {
    const k: string = e.trim().toLowerCase();
    if (k === 'question') {
      return '疑问表情';
    }
    if (k === 'negation') {
      return '否定表情';
    }
    if (k === 'emphasis') {
      return '强调表情';
    }
    if (k === 'neutral' || k.length === 0) {
      return '自然表情';
    }
    return `${e}表情`;
  }

  private readStr(v: string | undefined): string {
    if (v === undefined || v === null) {
      return '';
    }
    return v.trim();
  }

  private readStrArray(v: string[] | undefined): string[] {
    const out: string[] = [];
    if (v === undefined || v === null || !Array.isArray(v)) {
      return out;
    }
    for (let i: number = 0; i < v.length; i++) {
      const item: string = v[i];
      if (item !== undefined && item !== null) {
        const s: string = String(item).trim();
        if (s.length > 0) {
          out.push(s);
        }
      }
    }
    return out;
  }

  /** 真实 HTTP：POST {犀照base}/sign/lang，带 X-Sync-Token；返回真实响应或真实错误原因 */
  private async postSignLang(text: string): Promise<SignLangHttpOutcome> {
    try {
      const ctx: common.UIAbilityContext = getContext(this) as common.UIAbilityContext;
      await agentRepo.ensureInit(ctx);
    } catch (e) {
      console.error(`[SignTalk] agentRepo ensureInit: ${JSON.stringify(e)}`);
    }
    const cfg: AgentConfig = agentRepo.getConfig();
    let base: string = cfg.baseUrl.trim();
    while (base.length > 0 && base.charAt(base.length - 1) === '/') {
      base = base.substring(0, base.length - 1);
    }
    if (base.length === 0) {
      return {
        ok: false, code: 0, text: '',
        error: '未配置犀照基础地址：请在「设置 → 同步与令牌」填写并保存后重试'
      };
    }
    const lower: string = base.toLowerCase();
    if (!lower.startsWith('http://') && !lower.startsWith('https://')) {
      return { ok: false, code: 0, text: '', error: '犀照基础地址必须以 http:// 或 https:// 开头' };
    }
    const token: string = cfg.token.trim();
    if (token.length === 0) {
      return {
        ok: false, code: 0, text: '',
        error: '未配置桌面同步令牌（X-Sync-Token）：请在「设置 → 同步与令牌」填写与桌面犀照一致的令牌后重试'
      };
    }
    const header: Record<string, string> = {
      'Content-Type': 'application/json',
      'Accept': 'application/json',
      'X-Sync-Token': token
    };
    const payload: SignLangRequestBody = { text: text };
    const req: http.HttpRequest = http.createHttp();
    try {
      const res: http.HttpResponse = await req.request(`${base}/sign/lang`, {
        method: http.RequestMethod.POST,
        header: header,
        extraData: JSON.stringify(payload),
        expectDataType: http.HttpDataType.STRING,
        connectTimeout: 8000,
        readTimeout: 60000
      });
      const body: string = typeof res.result === 'string' ? res.result as string : '';
      if (res.responseCode !== 200) {
        const detail: string = agentBackendMessage(body);
        return { ok: false, code: res.responseCode, text: body, error: agentHttpMessage(res.responseCode, detail) };
      }
      return { ok: true, code: res.responseCode, text: body, error: '' };
    } catch (e) {
      return {
        ok: false, code: 0, text: '',
        error: `网络请求失败：${agentErrorMessage(e)}。请检查网络连接、犀照基础地址与证书。`
      };
    } finally {
      req.destroy();
    }
  }

  /** 整句/多句文字或语音转写 → 大模型手语语序（/sign/lang）→ 3D 数字人逐词连续演示 */
  private async runAiSentenceDemo(rawText: string, trigger: string): Promise<void> {
    const text: string = rawText.trim();
    if (text.length === 0) {
      promptAction.showToast({ message: '请先输入整句/多句文字或语音转写' });
      return;
    }
    if (!this.avatarLoaded) {
      this.aiError = '3D 数字人页面尚未加载完成，请稍候再试';
      this.aiStatus = '等待 3D 页面加载';
      promptAction.showToast({ message: '3D 数字人页面尚未加载完成，请稍候' });
      return;
    }
    if (!this.avatarReady) {
      this.aiError = '3D 数字人尚未就绪（模型加载中或 WebGL 不可用），暂不能演示整句手语';
      this.aiStatus = '等待数字人就绪';
      promptAction.showToast({ message: '3D 数字人尚未就绪，请稍候重试' });
      return;
    }
    if (this.aiBusy) {
      this.inputHint = '上一条整句语序请求仍在进行中，请稍候或先停止演示';
      promptAction.showToast({ message: '正在生成手语语序，请稍候' });
      return;
    }
    if (this.voiceRunning && trigger !== '语音转写') {
      this.stopVoice();
    }
    this.signLangSeq++;
    const seq: number = this.signLangSeq;
    this.aiBusy = true;
    this.aiError = '';
    this.aiFallbackOffered = false;
    this.aiOriginText = text;
    this.aiSourceLabel = '大模型 /sign/lang';
    this.aiStatus = `正在调用大模型重组手语语序（${trigger}）…`;
    this.aiGlossText = '';
    this.aiGlossDetail = '';
    this.aiExpressionHint = '';
    this.aiSummary = '';
    this.aiWarnText = '';
    this.aiUnsupportedText = '';
    this.inputHint = '正在调用大模型（POST /sign/lang）重组手语语序，请稍候…';
    const outcome: SignLangHttpOutcome = await this.postSignLang(text);
    if (this.disposed || seq !== this.signLangSeq) {
      return;
    }
    this.aiBusy = false;
    if (!outcome.ok) {
      this.handleAiFailure(outcome.error);
      return;
    }
    let resp: SignLangResponse | null = null;
    try {
      resp = JSON.parse(outcome.text) as SignLangResponse;
    } catch (e) {
      resp = null;
    }
    if (resp === null) {
      const snippet: string = outcome.text.length > 120 ? outcome.text.substring(0, 120) + '…' : outcome.text;
      this.handleAiFailure(`后端返回了无法解析的 JSON：${snippet}`);
      return;
    }
    if (resp.ok !== true) {
      const msg: string = this.readStr(resp.message);
      const code: string = this.readStr(resp.code);
      const fallbackMsg: string = msg.length > 0 ? msg : agentBackendMessage(outcome.text);
      const codePart: string = code.length > 0 ? `（${code}）` : '';
      this.handleAiFailure(`大模型手语语序接口返回失败${codePart}：${fallbackMsg.length > 0 ? fallbackMsg : '未提供原因'}`);
      return;
    }
    const items: SignLangGlossItem[] = resp.gloss !== undefined && resp.gloss !== null && Array.isArray(resp.gloss)
      ? resp.gloss : [];
    const words: string[] = [];
    const details: string[] = [];
    for (let i: number = 0; i < items.length; i++) {
      const it: SignLangGlossItem = items[i];
      if (it === undefined || it === null) {
        continue;
      }
      const w: string = this.readStr(it.word);
      if (w.length === 0) {
        continue;
      }
      words.push(w);
      const ty: string = this.readStr(it.type);
      const em: string = this.emotionLabel(this.readStr(it.emotion));
      const emPart: string = em.length > 0 ? `·${em}表情` : '';
      details.push(`${i + 1}.${w}（${this.signTypeLabel(ty)}${emPart}）`);
    }
    if (words.length === 0) {
      this.handleAiFailure('大模型返回的 gloss 为空，无法生成整句手语演示（句子中可能没有可表达的手语词）');
      return;
    }
    const joined: string = words.join(' ');
    this.aiGlossText = joined;
    this.aiGlossDetail = details.join(' → ');
    this.aiExpressionHint = this.expressionHint(this.readStr(resp.expression));
    this.aiSummary = this.readStr(resp.summary);
    this.aiUnsupportedText = this.readStrArray(resp.unsupported).join('、');
    this.aiWarnText = this.readStrArray(resp.warnings).join('；');
    this.aiSourceLabel = '大模型 /sign/lang';
    this.aiStatus = `语序已生成（${words.length} 个手语词），开始 3D 演示…`;
    this.aiError = '';
    this.aiFallbackOffered = false;
    this.bigText = text;
    this.startAiAvatarPlay(joined, text);
  }

  private startAiAvatarPlay(glossText: string, originText: string): void {
    const glossJson: string = JSON.stringify(glossText);
    const script: string = `(function(){try{if(!window.XZSignAvatarMobile)return 'missing';`
      + `window.XZSignAvatarMobile.playText(${glossJson},{speed:${this.avatarSpeed}});return 'started';}`
      + `catch(e){return 'error:'+String(e&&e.message||e);}})()`;
    this.avatarSourceTag = AI_SOURCE_TAG;
    this.avatarError = '';
    this.avatarSkipped = '';
    this.bigText = originText;
    this.inputHint = `AI 语序 3D 演示：${glossText}`;
    this.runAvatarScript(script, 'playTextAI');
  }

  private handleAiFailure(reason: string): void {
    this.aiBusy = false;
    this.aiStatus = '大模型手语语序失败（未进行 3D 播放）';
    this.aiError = reason;
    this.aiFallbackOffered = true;
    this.avatarSourceTag = '';
    this.inputHint = '大模型语序接口失败；可重试，或点击「本地分词演示（未经大模型语序重组）」';
    promptAction.showToast({ message: '大模型手语语序接口失败，已显示真实原因' });
  }

  /** 透明备选：本地分词演示（未经大模型语序重组）；复用引擎 segmentText/playText，不冒充大模型 */
  private startLocalFallbackDemo(): void {
    const raw: string = this.aiOriginText.trim().length > 0 ? this.aiOriginText.trim() : this.inputText.trim();
    if (raw.length === 0) {
      promptAction.showToast({ message: '没有可演示的文字' });
      return;
    }
    if (!this.avatarLoaded || !this.avatarReady) {
      promptAction.showToast({ message: '3D 数字人尚未就绪，请稍候重试' });
      return;
    }
    if (this.voiceRunning) {
      this.stopVoice();
    }
    this.signLangSeq++;
    const seq: number = this.signLangSeq;
    this.aiSourceLabel = LOCAL_FALLBACK_SOURCE_TAG;
    this.aiStatus = '正在本地分词演示（未经大模型语序重组）…';
    this.aiError = '';
    this.aiFallbackOffered = false;
    this.aiExpressionHint = '无（未调用大模型，无表情/语序重组）';
    this.aiSummary = '';
    this.aiWarnText = '';
    this.aiUnsupportedText = '';
    this.aiGlossDetail = '本地引擎最长匹配分词（window.XZSignAvatar.segmentText），未经大模型语序重组';
    this.avatarSourceTag = LOCAL_FALLBACK_SOURCE_TAG;
    this.avatarError = '';
    this.avatarSkipped = '';
    this.bigText = raw;
    this.inputHint = `本地分词演示（未经大模型语序重组）：${raw}`;
    const rawJson: string = JSON.stringify(raw);
    const playScript: string = `(function(){try{if(!window.XZSignAvatarMobile)return 'missing';`
      + `window.XZSignAvatarMobile.playText(${rawJson},{speed:${this.avatarSpeed}});return 'started';}`
      + `catch(e){return 'error:'+String(e&&e.message||e);}})()`;
    this.runAvatarScript(playScript, 'playTextLocalFallback');
    const segScript: string = `(function(){try{var s=window.XZSignAvatar&&window.XZSignAvatar.segmentText?`
      + `window.XZSignAvatar.segmentText(${rawJson}):null;if(!s)return '';var o=[];for(var i=0;i<s.length;i++){`
      + `if(s[i]&&!s[i].separator)o.push(s[i].word);}return o.join(' ');}catch(e){return '';}})()`;
    try {
      this.avatarController.runJavaScript(segScript, (err: BusinessError, result: string): void => {
        if (this.disposed || err || seq !== this.signLangSeq) {
          return;
        }
        let s: string = result !== undefined && result !== null ? result.trim() : '';
        if (s.charAt(0) === '"') {
          try {
            s = JSON.parse(s) as string;
          } catch (e) {
            return;
          }
        }
        if (s.length > 0) {
          this.aiGlossText = s;
        }
      });
    } catch (e) {
      console.error(`[SignTalk] local segment query: ${JSON.stringify(e)}`);
    }
  }

  /* ================= 语音转写（真实 SpeechAdapter + MicCapturer） ================= */

  private releaseVoice(): void {
    const session: SpeechAdapter | null = this.voiceSession;
    this.voiceSession = null;
    this.voiceGen++;
    if (session !== null) {
      session.stop().catch((e: Object): void => {
        console.error(`[SignTalk] release voice: ${JSON.stringify(e)}`);
      });
    }
    if (this.voiceOwnsMic) {
      this.voiceOwnsMic = false;
      micCapturer.stop().catch((e: Object): void => {
        console.error(`[SignTalk] release mic: ${JSON.stringify(e)}`);
      });
    }
    this.voiceRunning = false;
    this.voicePartial = '';
  }

  private async startVoice(): Promise<void> {
    if (this.voiceBusy || this.voiceRunning) {
      return;
    }
    this.voiceBusy = true;
    this.voiceError = '';
    this.voicePartial = '';
    this.voiceStatus = '正在检查麦克风权限…';
    try {
      const ctx: common.UIAbilityContext = getContext(this) as common.UIAbilityContext;
      const granted: boolean = await PermissionService.microphone(ctx);
      if (this.disposed) {
        return;
      }
      if (!granted) {
        this.voiceStatus = '语音转写：未授权麦克风权限';
        this.voiceError = '未获得麦克风权限，请在系统设置中允许后重试，或手动输入文字';
        return;
      }
      if (micCapturer.isRunning()) {
        this.voiceStatus = '语音转写：麦克风被占用';
        this.voiceError = '麦克风正被其他功能占用（如会议录音 / 实时语音对话），请先停止后再开始语音转写';
        return;
      }
      this.voiceGen++;
      const gen: number = this.voiceGen;
      const session: SpeechAdapter = SpeechAdapter.createIsolatedSession();
      this.voiceSession = session;
      this.voiceStatus = '正在准备识别引擎…';
      await session.prepare({
        onPartial: (text: string): void => {
          if (gen === this.voiceGen && !this.disposed) {
            this.voicePartial = text;
          }
        },
        onFinal: (ev: RecognitionEvent): void => {
          if (gen !== this.voiceGen || this.disposed) {
            return;
          }
          const t: string = ev.text.trim();
          if (t.length > 0) {
            this.inputText = this.inputText.length > 0 ? `${this.inputText} ${t}` : t;
            this.voicePartial = '';
            if (this.avatarLoaded && this.avatarReady) {
              this.inputHint = '语音转写完成，正在送入整句手语演示（AI 语序）…';
              void this.runAiSentenceDemo(this.inputText, '语音转写');
            } else {
              this.inputHint = '已追加语音转写文字；3D 数字人尚未就绪，就绪后可点击「3D 整句手语演示（AI 语序）」';
            }
          } else {
            this.voicePartial = '';
          }
        },
        onVad: (): void => {},
        onError: (code: number, message: string): void => {
          if (gen !== this.voiceGen) {
            return;
          }
          this.releaseVoice();
          if (!this.disposed) {
            this.voiceError = `${message}`;
            this.voiceStatus = `语音转写不可用（${code}）`;
            console.error(`[SignTalk] voice error ${code}: ${message}`);
          }
        },
        onBackend: (backend: string): void => {
          if (gen === this.voiceGen && !this.disposed) {
            this.voiceStatus = `识别后端：${backend === 'doubao' ? '豆包流式' : (backend === 'deepseek' ? '豆包分段识别' : (backend === 'unavailable' ? '不可用' : backend))}`;
          }
        }
      });
      if (gen !== this.voiceGen || this.disposed) {
        session.stop().catch((): void => {});
        return;
      }
      if (session.needsExternalMic()) {
        this.voiceStatus = '正在启动麦克风…';
        await micCapturer.start((buf: ArrayBuffer): void => {
          if (gen === this.voiceGen && this.voiceSession !== null) {
            this.voiceSession.writeAudio(buf);
          }
        });
        this.voiceOwnsMic = true;
      }
      if (gen !== this.voiceGen || this.disposed) {
        this.releaseVoice();
        return;
      }
      await session.start();
      if (gen === this.voiceGen && !this.disposed) {
        const backend: string = session.currentBackend();
        if (backend === 'unavailable') {
          this.releaseVoice();
          if (this.voiceError.length === 0) {
            this.voiceError = '语音识别引擎不可用：请检查豆包/端侧配置与网络';
            this.voiceStatus = '语音转写：不可用';
          }
        } else {
          this.voiceRunning = true;
          this.voiceStatus = `正在聆听（${backend === 'doubao' ? '豆包流式' : (backend === 'deepseek' ? '豆包分段识别' : backend)}）…`;
        }
      }
    } catch (e) {
      if (!this.disposed) {
        this.releaseVoice();
        this.voiceError = `语音启动失败：${JSON.stringify(e)}`;
        this.voiceStatus = '语音转写：启动失败';
      }
    } finally {
      this.voiceBusy = false;
    }
  }

  private async stopVoice(): Promise<void> {
    if (!this.voiceRunning && this.voiceSession === null) {
      return;
    }
    const session: SpeechAdapter | null = this.voiceSession;
    this.voiceRunning = false;
    this.voiceBusy = true;
    this.voiceStatus = '正在停止语音转写…';
    try {
      if (session !== null) {
        await session.stop();
      }
    } catch (e) {
      console.error(`[SignTalk] stop voice: ${JSON.stringify(e)}`);
    }
    if (this.voiceOwnsMic) {
      this.voiceOwnsMic = false;
      try {
        await micCapturer.stop();
      } catch (e) {
        console.error(`[SignTalk] stop mic: ${JSON.stringify(e)}`);
      }
    }
    this.voiceSession = null;
    this.voiceGen++;
    this.voicePartial = '';
    this.voiceBusy = false;
    if (!this.disposed) {
      this.voiceStatus = '语音转写：已停止';
    }
  }

  /* ================= 全双工语音（commitText，非 TTS） ================= */

  private handleDuplexEvent(ev: DuplexVoiceEvent): void {
    if (this.disposed) {
      return;
    }
    if (ev.type === 'status') {
      if (ev.text.length > 0) {
        this.duplexStatus = ev.text;
      }
      return;
    }
    if (ev.type === 'assistant') {
      if (ev.final) {
        this.duplexPartial += ev.text;
        const t: string = this.duplexPartial.trim();
        if (t.length > 0) {
          this.duplexReply = t;
          this.bigText = t;
          this.maybeAutoSignReply(t);
        }
        this.duplexPartial = '';
      } else if (ev.text.length > 0) {
        this.duplexPartial += ev.text;
      }
      return;
    }
    if (ev.type === 'error') {
      this.duplexError = ev.text;
      this.duplexStatus = '全双工语音：发生错误';
      return;
    }
    if (ev.type === 'ended') {
      this.duplexRunning = false;
      this.duplexBusy = false;
      this.duplexStatus = ev.text.length > 0 ? ev.text : '全双工语音：已结束';
      this.duplexPartial = '';
    }
  }

  private duplexStatusIsError(): boolean {
    return this.duplexStatus.indexOf('失败') >= 0 || this.duplexStatus.indexOf('错误') >= 0
      || this.duplexStatus.indexOf('未授权') >= 0 || this.duplexStatus.indexOf('不可用') >= 0;
  }

  private async ensureDuplexStarted(): Promise<boolean> {
    if (this.duplexRunning && duplexRealtimeVoice.isActive()) {
      return true;
    }
    if (this.duplexBusy) {
      return false;
    }
    const ctx: common.UIAbilityContext = getContext(this) as common.UIAbilityContext;
    const micOk: boolean = await PermissionService.microphone(ctx);
    if (this.disposed) {
      return false;
    }
    if (!micOk) {
      this.duplexStatus = '全双工语音：麦克风权限未授权';
      this.duplexError = '麦克风权限未授权（请到 设置 → 应用 → 闻简 → 权限 开启）';
      promptAction.showToast({ message: '麦克风未授权，无法开启全双工语音' });
      return false;
    }
    if (micCapturer.isRunning()) {
      this.duplexStatus = '全双工语音：麦克风被占用';
      this.duplexError = '麦克风正被语音转写等功能占用，请先停止语音转写后再发送';
      return false;
    }
    this.duplexBusy = true;
    this.duplexError = '';
    this.duplexStatus = '全双工语音：正在连接豆包全双工…';
    const r: DuplexStartResult = await duplexRealtimeVoice.start();
    this.duplexBusy = false;
    if (this.disposed) {
      return false;
    }
    if (!r.ok) {
      this.duplexRunning = false;
      this.duplexStatus = '全双工语音：启动失败';
      this.duplexError = r.error;
      promptAction.showToast({ message: r.error });
      return false;
    }
    this.duplexRunning = true;
    this.duplexStatus = '全双工语音中 · 文字已由实时模型语音说出';
    if (r.warning.length > 0) {
      this.duplexError = r.warning;
    }
    return true;
  }

  /** 把整理后的识别文字送入全双工实时模型语音说出（非 TTS） */
  private async speakRecognized(): Promise<void> {
    const clean: string = this.recText.trim();
    if (clean.length === 0) {
      promptAction.showToast({ message: '识别结果为空：请重新对准镜头识别，或直接语音/文字输入' });
      return;
    }
    this.bigText = clean;
    if (this.disposed) {
      return;
    }
    if (!this.duplexRunning) {
      const started: boolean = await this.ensureDuplexStarted();
      if (!started || this.disposed) {
        return;
      }
    }
    this.duplexBusy = true;
    this.autoSignReply = true;
    this.lastAutoSignReply = '';
    const r: DuplexStartResult = await duplexRealtimeVoice.commitText(clean);
    this.duplexBusy = false;
    if (this.disposed) {
      return;
    }
    if (!r.ok) {
      this.autoSignReply = false;
      this.duplexError = r.error;
      this.duplexStatus = '全双工语音：发送失败';
      promptAction.showToast({ message: r.error });
      return;
    }
    this.duplexError = '';
    this.duplexStatus = '正在语音说出（回复文本将自动送 3D 手语演示）…';
  }

  /** 手语识别 → 大模型（全双工）回复文本 → 自动送整句手语演示（/sign/lang → 3D 播放） */
  private maybeAutoSignReply(reply: string): void {
    if (!this.autoSignReply || this.disposed) {
      return;
    }
    const t: string = reply.trim();
    if (t.length === 0 || t === this.lastAutoSignReply) {
      return;
    }
    this.lastAutoSignReply = t;
    this.duplexStatus = '大模型回复已上屏，正在生成 3D 手语演示…';
    if (this.tab !== 0) {
      this.switchTab(0);
    }
    void this.runAiSentenceDemo(t, '大模型回复');
  }

  private async stopDuplex(): Promise<void> {
    this.duplexBusy = true;
    try {
      await duplexRealtimeVoice.stop();
    } catch (e) {
      console.error(`[SignTalk] stop duplex: ${JSON.stringify(e)}`);
    }
    this.duplexBusy = false;
    if (this.disposed) {
      return;
    }
    this.autoSignReply = false;
    this.duplexRunning = false;
    this.duplexStatus = '全双工语音：已结束';
    this.duplexError = '';
    this.duplexPartial = '';
  }

  /* ================= 手语识别网页（ArkWeb，保持原能力） ================= */

  private switchTab(next: number): void {
    if (next === this.tab) {
      return;
    }
    if (next === 1 && this.avatarFullscreen) {
      this.setAvatarFullscreen(false);
    }
    if (next === 1 && !this.webMounted) {
      this.webMounted = true;
      this.webStatus = '正在加载手语识别页…';
      this.webError = '';
      void this.ensureCameraForWeb();
      this.bigText = DEFAULT_BIG_TEXT;
    }
    this.tab = next;
  }

  private async ensureCameraForWeb(): Promise<void> {
    try {
      const ctx: common.UIAbilityContext = getContext(this) as common.UIAbilityContext;
      const ok: boolean = await PermissionService.camera(ctx);
      if (this.disposed) {
        return;
      }
      if (!ok) {
        this.webError = '相机权限未授权：请在系统设置中允许「闻简」使用相机；也可在识别页内再点「启动摄像头」重试';
      }
    } catch (e) {
      console.error(`[SignTalk] camera permission: ${JSON.stringify(e)}`);
    }
  }

  private escapeJs(s: string): string {
    let out: string = '';
    for (let i: number = 0; i < s.length; i++) {
      const ch: string = s.charAt(i);
      if (ch === '\\' || ch === '\'' || ch === '"') {
        out += '\\' + ch;
      } else if (ch === '\n' || ch === '\r') {
        out += ' ';
      } else {
        out += ch;
      }
    }
    return out;
  }

  private callWeb(cmd: string, arg: string): void {
    if (!this.webLoaded) {
      return;
    }
    const script: string = `window.xzSignCmd && window.xzSignCmd('${this.escapeJs(cmd)}','${this.escapeJs(arg)}')`;
    try {
      this.webController.runJavaScript(script, (err: BusinessError, result: string): void => {
        if (err) {
          console.error(`[SignTalk] callWeb ${cmd} err: ${JSON.stringify(err)}`);
        }
      });
    } catch (e) {
      console.error(`[SignTalk] callWeb ${cmd} exception: ${JSON.stringify(e)}`);
    }
  }

  private startPolling(): void {
    this.stopPolling();
    this.pollTimer = setInterval((): void => {
      this.pollWebState();
    }, 1000);
    this.pollWebState();
  }

  private stopPolling(): void {
    if (this.pollTimer >= 0) {
      clearInterval(this.pollTimer);
      this.pollTimer = -1;
    }
  }

  private parseWebState(result: string): WebState | null {
    if (result === undefined || result === null) {
      return null;
    }
    let s: string = result.trim();
    if (s.length === 0) {
      return null;
    }
    if (s.charAt(0) === '"') {
      try {
        s = JSON.parse(s) as string;
      } catch (e) {
        return null;
      }
    }
    if (s.length === 0 || s.charAt(0) !== '{') {
      return null;
    }
    try {
      return JSON.parse(s) as WebState;
    } catch (e) {
      return null;
    }
  }

  private pollWebState(): void {
    if (this.disposed || !this.webLoaded) {
      return;
    }
    try {
      this.webController.runJavaScript('window.xzSignState ? window.xzSignState() : ""',
        (err: BusinessError, result: string): void => {
          if (this.disposed || err) {
            return;
          }
          const st: WebState | null = this.parseWebState(result);
          if (st === null) {
            return;
          }
          if (st.status !== undefined && st.status.length > 0) {
            this.webStatus = st.status;
          }
          this.webError = st.error !== undefined ? st.error : '';
          this.webCamActive = st.camActive === true;
          this.webTemplateCount = st.templates !== undefined ? st.templates : 0;
          this.webDictCount = st.dictCount !== undefined ? st.dictCount : 0;
          const phrase: string = st.phrase !== undefined ? st.phrase.trim() : '';
          if (phrase.length > 0) {
            this.appendRecognized(phrase);
          } else {
            this.lastWebPhrase = '';
          }
        });
    } catch (e) {
      console.error(`[SignTalk] pollWebState: ${JSON.stringify(e)}`);
    }
  }

  private appendRecognized(text: string): void {
    const t: string = text.trim();
    if (t.length === 0) {
      return;
    }
    if (t === this.lastWebPhrase) {
      return;
    }
    this.lastWebPhrase = t;
    this.recText = this.recText.length > 0 ? `${this.recText} ${t}` : t;
    this.recHint = `已回传手语识别结果：${t}（可编辑修正后发送）`;
    this.bigText = t;
  }

  private handleBridge(type: string, payload: string): void {
    if (this.disposed) {
      return;
    }
    if (type === 'recognize') {
      try {
        const p: WebRecognizePayload = JSON.parse(payload) as WebRecognizePayload;
        if (p.text !== undefined && p.text.length > 0) {
          this.appendRecognized(p.text);
        }
      } catch (e) {
        console.error(`[SignTalk] bridge recognize parse: ${JSON.stringify(e)}`);
      }
      return;
    }
    if (type === 'templates') {
      try {
        const p: WebTemplatesPayload = JSON.parse(payload) as WebTemplatesPayload;
        const words: string[] = [];
        if (p.templates !== undefined && Array.isArray(p.templates)) {
          for (let i: number = 0; i < p.templates.length; i++) {
            words.push(p.templates[i].word);
          }
        }
        this.webTemplates = words;
        this.webTemplateCount = words.length;
      } catch (e) {
        console.error(`[SignTalk] bridge templates parse: ${JSON.stringify(e)}`);
      }
    }
  }

  /* ================= UI 辅助 ================= */

  private bigFontSize(): number {
    const len: number = this.bigText.length;
    if (len <= 14) {
      return 28;
    }
    if (len <= 28) {
      return 22;
    }
    if (len <= 50) {
      return 18;
    }
    return 15;
  }

  private speedLabel(): string {
    return `语速 ${this.avatarSpeed.toFixed(2).replace(/0+$/, '').replace(/\.$/, '')}x`;
  }

  /* ================= UI ================= */

  @Builder
  bigDisplay() {
    Column({ space: 2 }) {
      Row() {
        Text('大字显示区（供对方阅读）')
          .fontSize(10)
          .fontColor(Theme.TEXT_SECONDARY)
        Blank()
        Text(this.duplexRunning ? this.duplexStatus : '')
          .fontSize(10)
          .fontColor(this.duplexStatusIsError() ? Theme.ERROR : Theme.TEXT_SECONDARY)
          .maxLines(1)
          .textOverflow({ overflow: TextOverflow.Ellipsis })
          .layoutWeight(1)
          .textAlign(TextAlign.End)
      }
      .width('100%')

      Text(this.bigText)
        .fontSize(this.bigFontSize())
        .fontWeight(FontWeight.Bold)
        .fontColor(Theme.TEXT_PRIMARY)
        .width('100%')
        .textAlign(TextAlign.Center)
        .lineHeight(this.bigFontSize() + 8)
        .padding({ top: 4, bottom: 4, left: 4, right: 4 })
        .maxLines(2)
        .textOverflow({ overflow: TextOverflow.Ellipsis })
    }
    .width('100%')
    .padding(8)
    .backgroundColor(Theme.GLASS_STRONG)
    .borderRadius(14)
    .border({ width: 1, color: Theme.GLASS_BORDER })
    .shadow({ radius: 12, color: Theme.SHADOW, offsetY: 4 })
  }

  @Builder
  tabBar() {
    Row({ space: 8 }) {
      Button('3D 数字人演示')
        .fontSize(13)
        .fontWeight(FontWeight.Medium)
        .fontColor(this.tab === 0 ? '#FFFFFF' : Theme.TEXT_PRIMARY)
        .backgroundColor(this.tab === 0 ? Theme.QUANTUM_BLUE : '#FFFFFF')
        .border({ width: 1, color: Theme.GLASS_BORDER })
        .borderRadius(13)
        .height(36)
        .layoutWeight(1)
        .onClick((): void => {
          this.switchTab(0);
        })
      Button('手语识别 → 文字')
        .fontSize(13)
        .fontWeight(FontWeight.Medium)
        .fontColor(this.tab === 1 ? '#FFFFFF' : Theme.TEXT_PRIMARY)
        .backgroundColor(this.tab === 1 ? Theme.ENERGY_CYAN : '#FFFFFF')
        .border({ width: 1, color: Theme.GLASS_BORDER })
        .borderRadius(13)
        .height(36)
        .layoutWeight(1)
        .onClick((): void => {
          this.switchTab(1);
        })
    }
    .width('100%')
  }

  @Builder
  avatarStage() {
    Stack() {
      Web({ src: $rawfile('signavatar/index.html'), controller: this.avatarController })
        .javaScriptAccess(true)
        .domStorageAccess(true)
        .fileAccess(true)
        .onInterceptRequest((event: OnInterceptRequestEvent): WebResourceResponse | null => {
          return this.interceptAvatarRequest(event);
        })
        .onPageBegin((event: OnPageBeginEvent): void => {
          this.avatarLoaded = false;
          this.avatarStatus = '正在加载 3D 数字人页面…';
        })
        .onPageEnd((event: OnPageEndEvent): void => {
          if (this.disposed) {
            return;
          }
          this.avatarLoaded = true;
          this.avatarStatus = '3D 数字人模型加载中…';
          if (this.avatarFullscreen) {
            this.runAvatarScript('window.XZSignAvatarMobile && window.XZSignAvatarMobile.setFullscreen(true)', 'setFullscreen');
          }
          this.startAvatarPolling();
        })
        .onConsole((event: OnConsoleEvent): boolean => {
          try {
            const msg: string = event.message.getMessage();
            console.info(`[SignAvatarWeb] ${msg}`);
            const shortMsg: string = msg.length > 120 ? msg.substring(0, 120) : msg;
            if (event.message.getMessageLevel() === MessageLevel.Error) {
              this.avatarDiag = shortMsg;
            } else if (!this.avatarReady && msg.indexOf('[SignAvatar') >= 0) {
              this.avatarDiag = shortMsg;
            }
          } catch (e) {
            console.error(`[SignTalk] onConsole: ${JSON.stringify(e)}`);
          }
          return false;
        })
        .onErrorReceive((event: OnErrorReceiveEvent): void => {
          try {
            const info: string = event.error.getErrorInfo();
            const code: number = event.error.getErrorCode();
            console.error(`[SignAvatarWeb] onErrorReceive ${code} ${info} url=${event.request.getRequestUrl()}`);
            if (event.request.isMainFrame()) {
              this.avatarError = `3D 页面加载失败（${code}）：${info}`;
            }
          } catch (e) {
            console.error(`[SignTalk] onErrorReceive: ${JSON.stringify(e)}`);
          }
        })
        .width('100%')
        .height('100%')

      // 常规模式：舞台右下角悬浮「全屏」切换按钮
      if (!this.avatarFullscreen) {
        Stack({ alignContent: Alignment.BottomEnd }) {
          Button('全屏')
            .fontSize(11)
            .fontWeight(FontWeight.Medium)
            .fontColor('#E2E8F0')
            .backgroundColor('rgba(15,23,42,0.68)')
            .border({ width: 1, color: 'rgba(148,163,184,0.35)' })
            .borderRadius(10)
            .height(30)
            .padding({ left: 10, right: 10 })
            .margin({ right: 8, bottom: 8 })
            .onClick((): void => {
              this.setAvatarFullscreen(true);
            })
        }
        .width('100%')
        .height('100%')
        .hitTestBehavior(HitTestMode.None)
      }
      // 全屏模式：仅保留悬浮控制条与字幕/输入条
      if (this.avatarFullscreen) {
        this.fullscreenOverlay()
      }
    }
    .width('100%')
    .height(this.avatarFullscreen ? this.pageHeight : this.stageHeight())
    .borderRadius(this.avatarFullscreen ? 0 : 16)
    .border({ width: this.avatarFullscreen ? 0 : 1, color: Theme.GLASS_BORDER })
    .backgroundColor('#0B1220')
    .clip(true)
  }

  @Builder
  fullscreenOverlay() {
    Column() {
      // 顶部悬浮控制条：还原 + 状态 + 语速 + 停止演示
      Row({ space: 6 }) {
        Button('还原')
          .fontSize(12)
          .fontWeight(FontWeight.Medium)
          .fontColor('#F8FAFC')
          .backgroundColor('rgba(30,41,59,0.88)')
          .border({ width: 1, color: 'rgba(148,163,184,0.35)' })
          .borderRadius(10)
          .height(32)
          .padding({ left: 10, right: 10 })
          .onClick((): void => {
            this.setAvatarFullscreen(false);
          })
        Text(`${this.avatarPlaying ? '演示中' : (this.avatarReady ? '就绪' : (this.avatarLoaded ? '加载中' : '未加载'))} · ${this.avatarStatus}`)
          .fontSize(11)
          .fontColor(this.avatarError.length > 0 ? '#FCA5A5' : '#CBD5E1')
          .layoutWeight(1)
          .maxLines(1)
          .textOverflow({ overflow: TextOverflow.Ellipsis })
        Button(this.speedLabel())
          .fontSize(12)
          .fontColor('#E2E8F0')
          .backgroundColor('rgba(30,41,59,0.88)')
          .border({ width: 1, color: 'rgba(148,163,184,0.35)' })
          .borderRadius(10)
          .height(32)
          .padding({ left: 10, right: 10 })
          .onClick((): void => {
            this.cycleAvatarSpeed();
          })
        Button('停止演示')
          .fontSize(12)
          .fontColor(this.avatarPlaying || this.aiBusy ? '#FCA5A5' : '#64748B')
          .backgroundColor('rgba(30,41,59,0.88)')
          .border({ width: 1, color: 'rgba(148,163,184,0.35)' })
          .borderRadius(10)
          .height(32)
          .padding({ left: 10, right: 10 })
          .enabled(this.avatarPlaying || this.aiBusy)
          .onClick((): void => {
            this.stopAvatarDemo();
          })
      }
      .width('100%')
      .padding({ left: 10, right: 10, top: 8, bottom: 6 })
      .backgroundColor('rgba(5,8,16,0.6)')

      Blank()

      // 底部悬浮区：大字幕 + 手语进度/错误提示 + 输入条
      Column({ space: 5 }) {
        Text(this.bigText)
          .fontSize(this.bigFontSize())
          .fontWeight(FontWeight.Bold)
          .fontColor('#F8FAFC')
          .width('100%')
          .textAlign(TextAlign.Center)
          .maxLines(2)
          .textOverflow({ overflow: TextOverflow.Ellipsis })
        if (this.avatarWord.length > 0 || this.avatarDesc.length > 0 || this.avatarTotal > 0) {
          Text(`${this.avatarTotal > 0 ? `${this.avatarIndex}/${this.avatarTotal} · ` : ''}${this.avatarWord.length > 0 ? this.avatarWord : '…'}${this.avatarDesc.length > 0 ? ' · ' + this.avatarDesc : ''}`)
            .fontSize(11)
            .fontColor('#94A3B8')
            .width('100%')
            .maxLines(1)
            .textOverflow({ overflow: TextOverflow.Ellipsis })
        }
        if (this.aiGlossText.length > 0) {
          Text(`手语语序：${this.aiGlossText}`)
            .fontSize(11)
            .fontColor('#CBD5E1')
            .width('100%')
            .maxLines(2)
            .textOverflow({ overflow: TextOverflow.Ellipsis })
        }
        if (this.aiError.length > 0) {
          Text(`错误：${this.aiError}`)
            .fontSize(11)
            .fontColor('#FCA5A5')
            .width('100%')
            .maxLines(2)
            .textOverflow({ overflow: TextOverflow.Ellipsis })
        }
        if (this.avatarError.length > 0) {
          Text(this.avatarError)
            .fontSize(11)
            .fontColor('#FCA5A5')
            .width('100%')
            .maxLines(2)
            .textOverflow({ overflow: TextOverflow.Ellipsis })
        }
        if (this.avatarVrmError.length > 0) {
          Text(this.avatarVrmError)
            .fontSize(11)
            .fontColor('#FCA5A5')
            .width('100%')
            .maxLines(2)
            .textOverflow({ overflow: TextOverflow.Ellipsis })
        }
        if (this.voiceError.length > 0) {
          Text(this.voiceError)
            .fontSize(11)
            .fontColor('#FCA5A5')
            .width('100%')
            .maxLines(2)
            .textOverflow({ overflow: TextOverflow.Ellipsis })
        }
        if (this.duplexError.length > 0) {
          Text(this.duplexError)
            .fontSize(11)
            .fontColor('#FCA5A5')
            .width('100%')
            .maxLines(2)
            .textOverflow({ overflow: TextOverflow.Ellipsis })
        }
        Row({ space: 6 }) {
          TextInput({ placeholder: '输入整句/多句文字，例如：我今天要去医院看病', text: this.inputText })
            .fontSize(14)
            .height(40)
            .layoutWeight(1)
            .fontColor('#F8FAFC')
            .placeholderColor('#94A3B8')
            .backgroundColor('rgba(30,41,59,0.88)')
            .border({ width: 1, color: 'rgba(148,163,184,0.35)' })
            .borderRadius(12)
            .onChange((value: string): void => {
              this.inputText = value;
            })
          Button(this.aiBusy ? '生成中…' : 'AI 语序演示')
            .fontSize(13)
            .fontWeight(FontWeight.Medium)
            .fontColor('#FFFFFF')
            .backgroundColor(this.aiBusy ? Theme.TEXT_TERTIARY : Theme.ACCENT_PURPLE)
            .borderRadius(12)
            .height(40)
            .padding({ left: 12, right: 12 })
            .enabled(!this.aiBusy && this.avatarReady && this.avatarLoaded && this.inputText.trim().length > 0)
            .onClick((): void => {
              const raw: string = this.inputText.trim();
              void this.runAiSentenceDemo(raw, '文字输入');
            })
        }
        .width('100%')
        .alignItems(VerticalAlign.Center)
        Row({ space: 6 }) {
          Button(this.avatarReady ? '数字人演示' : '数字人准备中…')
            .fontSize(12)
            .fontWeight(FontWeight.Medium)
            .fontColor('#FFFFFF')
            .backgroundColor(this.avatarReady ? Theme.QUANTUM_BLUE : Theme.TEXT_TERTIARY)
            .borderRadius(12)
            .height(36)
            .layoutWeight(1)
            .enabled(this.avatarReady && this.avatarLoaded && this.inputText.trim().length > 0)
            .onClick((): void => {
              this.startAvatarDemo();
            })
          Button(this.voiceRunning ? '停止语音转写' : (this.voiceBusy ? '语音处理中…' : '语音转文字'))
            .fontSize(12)
            .fontColor('#FFFFFF')
            .backgroundColor(this.voiceRunning ? Theme.ERROR : Theme.ENERGY_CYAN)
            .borderRadius(12)
            .height(36)
            .layoutWeight(1)
            .enabled(!this.voiceBusy)
            .onClick((): void => {
              if (this.voiceRunning) {
                this.stopVoice();
              } else {
                this.startVoice();
              }
            })
          Button('重播')
            .fontSize(12)
            .fontColor('#E2E8F0')
            .backgroundColor('rgba(30,41,59,0.88)')
            .border({ width: 1, color: 'rgba(148,163,184,0.35)' })
            .borderRadius(12)
            .height(36)
            .padding({ left: 12, right: 12 })
            .onClick((): void => {
              this.replayCurrentDemo();
            })
        }
        .width('100%')
      }
      .width('100%')
      .padding({ left: 10, right: 10, top: 8, bottom: 10 })
      .backgroundColor('rgba(5,8,16,0.72)')
    }
    .width('100%')
    .height('100%')
  }

  @Builder
  aiGlossPanel() {
    Column({ space: 3 }) {
      Row({ space: 6 }) {
        Text('AI 整句手语语序')
          .fontSize(11)
          .fontWeight(FontWeight.Medium)
          .fontColor(Theme.ACCENT_PURPLE)
        if (this.aiSourceLabel.length > 0) {
          Text(this.aiSourceLabel)
            .fontSize(9)
            .fontColor('#FFFFFF')
            .backgroundColor(this.aiSourceLabel === LOCAL_FALLBACK_SOURCE_TAG ? Theme.WARNING : Theme.ACCENT_PURPLE)
            .borderRadius(7)
            .padding({ left: 5, right: 5, top: 1, bottom: 1 })
            .maxLines(1)
            .textOverflow({ overflow: TextOverflow.Ellipsis })
        }
        Blank()
        if (this.aiExpressionHint.length > 0) {
          Text(this.aiExpressionHint)
            .fontSize(10)
            .fontColor(Theme.QUANTUM_BLUE)
            .maxLines(1)
            .textOverflow({ overflow: TextOverflow.Ellipsis })
        }
      }
      .width('100%')
      .alignItems(VerticalAlign.Center)

      if (this.aiOriginText.length > 0) {
        Text(`原句：${this.aiOriginText}`)
          .fontSize(10)
          .fontColor(Theme.TEXT_SECONDARY)
          .width('100%')
          .maxLines(2)
          .textOverflow({ overflow: TextOverflow.Ellipsis })
      }
      if (this.aiGlossText.length > 0) {
        Text(`手语语序（逐词）：${this.aiGlossText}`)
          .fontSize(12)
          .fontWeight(FontWeight.Medium)
          .fontColor(Theme.TEXT_PRIMARY)
          .width('100%')
          .maxLines(3)
          .textOverflow({ overflow: TextOverflow.Ellipsis })
      }
      if (this.aiGlossDetail.length > 0) {
        Text(this.aiGlossDetail)
          .fontSize(10)
          .fontColor(Theme.TEXT_SECONDARY)
          .width('100%')
          .maxLines(3)
          .textOverflow({ overflow: TextOverflow.Ellipsis })
      }
      if (this.aiSummary.length > 0) {
        Text(`语义摘要：${this.aiSummary}`)
          .fontSize(10)
          .fontColor(Theme.TEXT_SECONDARY)
          .width('100%')
          .maxLines(2)
          .textOverflow({ overflow: TextOverflow.Ellipsis })
      }
      if (this.aiWarnText.length > 0) {
        Text(`提示：${this.aiWarnText}`)
          .fontSize(10)
          .fontColor(Theme.WARNING)
          .width('100%')
          .maxLines(2)
          .textOverflow({ overflow: TextOverflow.Ellipsis })
      }
      if (this.aiUnsupportedText.length > 0) {
        Text(`未能直接表达：${this.aiUnsupportedText}`)
          .fontSize(10)
          .fontColor(Theme.WARNING)
          .width('100%')
          .maxLines(2)
          .textOverflow({ overflow: TextOverflow.Ellipsis })
      }
      if (this.aiStatus.length > 0) {
        Text(this.avatarSourceTag === AI_SOURCE_TAG && this.avatarPlaying
          ? `3D 播放中：${this.avatarWord.length > 0 ? this.avatarWord : '…'}（${this.avatarIndex}/${this.avatarTotal}）`
          : this.aiStatus)
          .fontSize(11)
          .fontColor(this.aiError.length > 0 ? Theme.ERROR : Theme.TEXT_SECONDARY)
          .width('100%')
          .maxLines(2)
          .textOverflow({ overflow: TextOverflow.Ellipsis })
      }
      if (this.aiError.length > 0) {
        Text(`错误：${this.aiError}`)
          .fontSize(11)
          .fontColor(Theme.ERROR)
          .width('100%')
          .maxLines(4)
          .textOverflow({ overflow: TextOverflow.Ellipsis })
      }
      if (this.aiFallbackOffered) {
        Button('本地分词演示（未经大模型语序重组）')
          .fontSize(11)
          .fontColor(Theme.TEXT_PRIMARY)
          .backgroundColor('#FFFFFF')
          .border({ width: 1, color: Theme.GLASS_BORDER })
          .borderRadius(10)
          .height(32)
          .enabled(this.avatarReady && this.avatarLoaded)
          .onClick((): void => {
            this.startLocalFallbackDemo();
          })
      }
    }
    .width('100%')
    .padding(8)
    .backgroundColor('#F6F3FF')
    .borderRadius(12)
    .border({ width: 1, color: Theme.GLASS_BORDER })
    .alignItems(HorizontalAlign.Start)
  }

  @Builder
  avatarTab() {
    Scroll() {
    Column({ space: 8 }) {
      // 3D 舞台（页面内自带字幕/加载/错误覆盖层）
      this.avatarStage()

      // 演示状态与输入面板（全屏舞台时隐藏，仅保留舞台上的悬浮控制条/字幕/输入条）
      if (!this.avatarFullscreen) {
      // 演示状态
      Column({ space: 3 }) {
        Row({ space: 6 }) {
          Text(this.avatarPlaying ? '演示中' : (this.avatarReady ? '就绪' : (this.avatarLoaded ? '加载中' : '未加载')))
            .fontSize(10)
            .fontColor('#FFFFFF')
            .backgroundColor(this.avatarPlaying ? Theme.QUANTUM_BLUE : (this.avatarReady ? Theme.SUCCESS : Theme.WARNING))
            .borderRadius(8)
            .padding({ left: 6, right: 6, top: 1, bottom: 1 })
          Text(this.avatarStatus)
            .fontSize(12)
            .fontWeight(FontWeight.Medium)
            .fontColor(this.avatarError.length > 0 ? Theme.ERROR : Theme.TEXT_PRIMARY)
            .layoutWeight(1)
            .maxLines(1)
            .textOverflow({ overflow: TextOverflow.Ellipsis })
          Text(this.avatarTotal > 0 ? `${this.avatarIndex}/${this.avatarTotal}` : '')
            .fontSize(11)
            .fontColor(Theme.TEXT_SECONDARY)
        }
        .width('100%')
        .alignItems(VerticalAlign.Center)

        if (this.avatarWord.length > 0 || this.avatarDesc.length > 0) {
          Text(this.avatarWord.length > 0
            ? `${this.avatarWord}${this.avatarDesc.length > 0 ? ' · ' + this.avatarDesc : ''}`
            : this.avatarDesc)
            .fontSize(11)
            .fontColor(Theme.TEXT_SECONDARY)
            .width('100%')
            .maxLines(2)
            .textOverflow({ overflow: TextOverflow.Ellipsis })
        }
        if (this.avatarError.length > 0) {
          Text(this.avatarError)
            .fontSize(11)
            .fontColor(Theme.ERROR)
            .width('100%')
            .maxLines(2)
            .textOverflow({ overflow: TextOverflow.Ellipsis })
        }
        if (this.avatarVrmError.length > 0) {
          Text(this.avatarVrmError)
            .fontSize(11)
            .fontColor(Theme.ERROR)
            .width('100%')
            .maxLines(2)
            .textOverflow({ overflow: TextOverflow.Ellipsis })
        }
        if (this.avatarSkipped.length > 0 && !this.avatarPlaying) {
          Text(`已跳过（无拼音/未收录，不伪造）：${this.avatarSkipped}`)
            .fontSize(11)
            .fontColor(Theme.WARNING)
            .width('100%')
            .maxLines(2)
            .textOverflow({ overflow: TextOverflow.Ellipsis })
        }
        if (this.avatarDiag.length > 0) {
          Text(`页面：${this.avatarDiag}`)
            .fontSize(10)
            .fontColor(Theme.WARNING)
            .width('100%')
            .maxLines(2)
            .textOverflow({ overflow: TextOverflow.Ellipsis })
        }
        if (!this.avatarReady && (this.avatarInfoLine.length > 0 || this.vrmInfo.length > 0)) {
          Text(`VRM ${this.vrmInfo} 拦截×${this.avatarInterceptCount}/总${this.avatarInterceptTotal} · info: ${this.avatarInfoLine}`)
            .fontSize(9)
            .fontColor(Theme.TEXT_SECONDARY)
            .width('100%')
            .maxLines(6)
            .textOverflow({ overflow: TextOverflow.Ellipsis })
        }
      }
      .width('100%')
      .padding(8)
      .backgroundColor(Theme.GLASS_CARD)
      .borderRadius(14)
      .border({ width: 1, color: Theme.GLASS_BORDER })

      // 输入与操作
      Column({ space: 7 }) {
        TextArea({ placeholder: '输入整句/多句文字，例如：我今天要去医院看病；也可先点「语音转文字」', text: this.inputText })
          .fontSize(15)
          .height(68)
          .backgroundColor('#FFFFFF')
          .borderRadius(12)
          .border({ width: 1, color: Theme.GLASS_BORDER })
          .onChange((value: string): void => {
            this.inputText = value;
          })
        Flex({ wrap: FlexWrap.Wrap, justifyContent: FlexAlign.Start, alignItems: ItemAlign.Center }) {
          Button(this.voiceRunning ? '停止语音转写' : (this.voiceBusy ? '语音处理中…' : '语音转文字'))
            .fontSize(13)
            .fontWeight(FontWeight.Medium)
            .fontColor('#FFFFFF')
            .backgroundColor(this.voiceRunning ? Theme.ERROR : Theme.ENERGY_CYAN)
            .borderRadius(12)
            .height(38)
            .enabled(!this.voiceBusy)
            .margin({ right: 6, bottom: 6 })
            .onClick((): void => {
              if (this.voiceRunning) {
                this.stopVoice();
              } else {
                this.startVoice();
              }
            })
          Button(this.avatarReady ? '数字人演示手语' : '数字人准备中…')
            .fontSize(13)
            .fontWeight(FontWeight.Medium)
            .fontColor('#FFFFFF')
            .backgroundColor(this.avatarReady ? Theme.QUANTUM_BLUE : Theme.TEXT_TERTIARY)
            .borderRadius(12)
            .height(38)
            .enabled(this.avatarReady && this.avatarLoaded && this.inputText.trim().length > 0)
            .margin({ right: 6, bottom: 6 })
            .onClick((): void => {
              this.startAvatarDemo();
            })
          Button(this.aiBusy ? 'AI 语序生成中…' : '3D 整句手语演示（AI 语序）')
            .fontSize(13)
            .fontWeight(FontWeight.Medium)
            .fontColor('#FFFFFF')
            .backgroundColor(this.aiBusy ? Theme.TEXT_TERTIARY : Theme.ACCENT_PURPLE)
            .borderRadius(12)
            .height(38)
            .enabled(!this.aiBusy && this.avatarReady && this.avatarLoaded && this.inputText.trim().length > 0)
            .margin({ right: 6, bottom: 6 })
            .onClick((): void => {
              const raw: string = this.inputText.trim();
              void this.runAiSentenceDemo(raw, '文字输入');
            })
          Button('停止演示')
            .fontSize(13)
            .fontColor(this.avatarPlaying || this.aiBusy ? Theme.ERROR : Theme.TEXT_TERTIARY)
            .backgroundColor('#FFFFFF')
            .border({ width: 1, color: this.avatarPlaying || this.aiBusy ? 'rgba(239,68,68,0.4)' : Theme.GLASS_BORDER })
            .borderRadius(12)
            .height(38)
            .enabled(this.avatarPlaying || this.aiBusy)
            .margin({ right: 6, bottom: 6 })
            .onClick((): void => {
              this.stopAvatarDemo();
            })
          Button(this.speedLabel())
            .fontSize(13)
            .fontColor(Theme.TEXT_PRIMARY)
            .backgroundColor('#FFFFFF')
            .border({ width: 1, color: Theme.GLASS_BORDER })
            .borderRadius(12)
            .height(38)
            .margin({ right: 6, bottom: 6 })
            .onClick((): void => {
              this.cycleAvatarSpeed();
            })
          Button('填入示例')
            .fontSize(13)
            .fontColor(Theme.TEXT_PRIMARY)
            .backgroundColor('#FFFFFF')
            .border({ width: 1, color: Theme.GLASS_BORDER })
            .borderRadius(12)
            .height(38)
            .margin({ right: 6, bottom: 6 })
            .onClick((): void => {
              this.inputText = '谢谢 帮助 水 冰箱';
              this.inputHint = '已填入示例：谢谢 帮助 水 冰箱（点击「数字人演示手语」或「3D 整句手语演示（AI 语序）」）';
            })
          Button('清空')
            .fontSize(13)
            .fontColor(Theme.TEXT_SECONDARY)
            .backgroundColor('#FFFFFF')
            .border({ width: 1, color: Theme.GLASS_BORDER })
            .borderRadius(12)
            .height(38)
            .margin({ right: 6, bottom: 6 })
            .onClick((): void => {
              this.inputText = '';
              this.inputHint = '已清空。输入整句/多句文字或语音转写后点击「3D 整句手语演示（AI 语序）」。';
              this.voicePartial = '';
              this.voiceError = '';
            })
        }
        .width('100%')

        Text(this.voiceRunning || this.voiceError.length > 0 ? this.voiceStatus : this.inputHint)
          .fontSize(11)
          .fontColor(this.voiceError.length > 0 ? Theme.ERROR : Theme.TEXT_SECONDARY)
          .width('100%')
          .maxLines(2)
          .textOverflow({ overflow: TextOverflow.Ellipsis })
        if (this.voicePartial.length > 0) {
          Text(`语音识别中：${this.voicePartial}`)
            .fontSize(12)
            .fontColor(Theme.TEXT_SECONDARY)
            .width('100%')
            .padding(6)
            .backgroundColor('#FFFFFF')
            .borderRadius(10)
            .maxLines(2)
            .textOverflow({ overflow: TextOverflow.Ellipsis })
        }
        if (this.voiceError.length > 0) {
          Text(this.voiceError)
            .fontSize(11)
            .fontColor(Theme.ERROR)
            .width('100%')
            .maxLines(2)
            .textOverflow({ overflow: TextOverflow.Ellipsis })
        }
        if (this.aiStatus.length > 0 || this.aiError.length > 0 || this.aiGlossText.length > 0
          || this.aiFallbackOffered || this.aiBusy) {
          this.aiGlossPanel()
        }
        Text(`手语动作词 ${this.avatarBuiltinCount > 0 ? this.avatarBuiltinCount : '—'} 个（含别名）+ 拼音字母指语 A–Z（${this.avatarLetterCount > 0 ? this.avatarLetterCount : '—'} 个示意手型）覆盖词典 ${this.avatarDictCount > 0 ? this.avatarDictCount : '—'} 词（计数由 3D 手语页面实时回传，— 表示尚未加载，不虚报）；字母指语为示意手型（可扩充），非官方法定手语标准动作；不含 TTS。`)
          .fontSize(10)
          .fontColor(Theme.TEXT_TERTIARY)
          .width('100%')
          .maxLines(3)
          .textOverflow({ overflow: TextOverflow.Ellipsis })
      }
      .width('100%')
      .padding(10)
      .backgroundColor(Theme.GLASS_CARD)
      .borderRadius(16)
      .border({ width: 1, color: Theme.GLASS_BORDER })
      }
    }
    .width('100%')
    .padding({ bottom: this.avatarFullscreen ? 0 : 16 })
    }
    .width('100%')
    .height('100%')
    .scrollBar(this.avatarFullscreen ? BarState.Off : BarState.Auto)
    .edgeEffect(this.avatarFullscreen ? EdgeEffect.None : EdgeEffect.Spring)
    .enableScrollInteraction(!this.avatarFullscreen)
  }

  @Builder
  signToTextTab() {
    Column({ space: 8 }) {
      this.bigDisplay()

      // 本地手语识别网页（摄像头 + HandLandmarker + 词典识别模板）
      Column({ space: 4 }) {
        Row({ space: 8 }) {
          Text('手语识别（本地网页 · 摄像头）')
            .fontSize(13)
            .fontWeight(FontWeight.Medium)
            .fontColor(Theme.TEXT_PRIMARY)
          Blank()
          Text(this.webCamActive ? '摄像头运行中' : (this.webLoaded ? '已加载 · 摄像头未启动' : this.webStatus))
            .fontSize(10)
            .fontColor(this.webError.length > 0 ? Theme.ERROR : Theme.TEXT_SECONDARY)
            .maxLines(1)
            .textOverflow({ overflow: TextOverflow.Ellipsis })
            .layoutWeight(1)
            .textAlign(TextAlign.End)
        }
        .width('100%')

        if (this.webError.length > 0) {
          Text(this.webError)
            .fontSize(11)
            .fontColor(Theme.ERROR)
            .width('100%')
            .maxLines(2)
            .textOverflow({ overflow: TextOverflow.Ellipsis })
        }
        if (this.webDiagnostic.length > 0) {
          Text(`页面提示：${this.webDiagnostic}`)
            .fontSize(10)
            .fontColor(Theme.WARNING)
            .width('100%')
            .maxLines(2)
            .textOverflow({ overflow: TextOverflow.Ellipsis })
        }
        Text(this.webLoaded
          ? `词典 ${this.webDictCount} 词 · 可用模板 ${this.webTemplateCount} 个${this.webTemplates.length > 0 ? '：' + this.webTemplates.slice(0, 6).join('、') + (this.webTemplates.length > 6 ? ' 等' : '') : ''}`
          : this.webStatus)
          .fontSize(10)
          .fontColor(Theme.TEXT_SECONDARY)
          .width('100%')
          .maxLines(2)
          .textOverflow({ overflow: TextOverflow.Ellipsis })
      }
      .width('100%')

      if (this.webMounted) {
        Web({ src: $rawfile('signweb/index.html'), controller: this.webController })
          .javaScriptAccess(true)
          .domStorageAccess(true)
          .fileAccess(true)
          .javaScriptProxy({
            object: this.bridge,
            name: 'xzNative',
            methodList: ['post'],
            controller: this.webController
          })
          .onPageBegin((event: OnPageBeginEvent): void => {
            this.webStatus = '手语识别页加载中…';
          })
          .onPageEnd((event: OnPageEndEvent): void => {
            this.webLoaded = true;
            this.webStatus = '手语识别页已加载';
            this.startPolling();
          })
          .onConsole((event: OnConsoleEvent): boolean => {
            try {
              const msg: string = event.message.getMessage();
              console.info(`[SignWeb] ${msg}`);
              if (event.message.getMessageLevel() === MessageLevel.Error) {
                this.webDiagnostic = msg.length > 120 ? msg.substring(0, 120) : msg;
              }
            } catch (e) {
              console.error(`[SignTalk] onConsole: ${JSON.stringify(e)}`);
            }
            return false;
          })
          .onErrorReceive((event: OnErrorReceiveEvent): void => {
            try {
              const info: string = event.error.getErrorInfo();
              const code: number = event.error.getErrorCode();
              console.error(`[SignWeb] onErrorReceive ${code} ${info} url=${event.request.getRequestUrl()}`);
              if (event.request.isMainFrame()) {
                this.webError = `页面加载失败（${code}）：${info}`;
              }
            } catch (e) {
              console.error(`[SignTalk] onErrorReceive: ${JSON.stringify(e)}`);
            }
          })
          .onPermissionRequest((event: OnPermissionRequestEvent): void => {
            if (event) {
              try {
                event.request.grant(event.request.getAccessibleResource());
                console.info('[SignWeb] permission granted for web page');
              } catch (e) {
                console.error(`[SignTalk] grant web permission: ${JSON.stringify(e)}`);
              }
            }
          })
          .width('100%')
          .layoutWeight(1)
          .borderRadius(14)
          .border({ width: 1, color: Theme.GLASS_BORDER })
          .backgroundColor('#F5F7FB')
      } else {
        Column({ space: 8 }) {
          Text('切换到本页后加载本地手语识别网页（摄像头 + 手部关键点模型 + 词典模板绑定）。')
            .fontSize(12)
            .fontColor(Theme.TEXT_SECONDARY)
            .textAlign(TextAlign.Center)
        }
        .width('100%')
        .layoutWeight(1)
        .justifyContent(FlexAlign.Center)
      }

      // 识别结果（可编辑修正）+ 全双工语音说出
      Column({ space: 5 }) {
        Text('识别结果 → 文字（可编辑修正）')
          .fontSize(12)
          .fontWeight(FontWeight.Medium)
          .fontColor(Theme.TEXT_PRIMARY)
          .width('100%')
        TextArea({ placeholder: '识别到的手语词会显示在这里，可直接修改', text: this.recText })
          .fontSize(15)
          .height(52)
          .backgroundColor('#FFFFFF')
          .borderRadius(12)
          .border({ width: 1, color: Theme.GLASS_BORDER })
          .onChange((value: string): void => {
            this.recText = value;
          })
        Row({ space: 6 }) {
          Button(this.duplexBusy ? '处理中…' : '大字上屏')
            .fontSize(12)
            .fontColor(Theme.TEXT_PRIMARY)
            .backgroundColor('#FFFFFF')
            .border({ width: 1, color: Theme.GLASS_BORDER })
            .borderRadius(11)
            .height(36)
            .enabled(!this.duplexBusy)
            .onClick((): void => {
              const t: string = this.recText.trim();
              if (t.length === 0) {
                promptAction.showToast({ message: '识别结果为空' });
                return;
              }
              this.bigText = t;
            })
          Button(this.duplexBusy ? '发送中…' : (this.duplexRunning ? '发送（全双工语音说出）' : '连接并语音说出（全双工）'))
            .fontSize(12)
            .fontWeight(FontWeight.Medium)
            .fontColor('#FFFFFF')
            .backgroundColor(Theme.QUANTUM_BLUE)
            .borderRadius(11)
            .height(36)
            .layoutWeight(1)
            .enabled(!this.duplexBusy)
            .onClick((): void => {
              this.speakRecognized();
            })
          Button('清空')
            .fontSize(12)
            .fontColor(Theme.TEXT_SECONDARY)
            .backgroundColor('#FFFFFF')
            .border({ width: 1, color: Theme.GLASS_BORDER })
            .borderRadius(11)
            .height(36)
            .onClick((): void => {
              this.recText = '';
              this.lastWebPhrase = '';
              this.duplexReply = '';
              this.recHint = '已清空识别结果';
            })
        }
        .width('100%')

        if (this.duplexRunning) {
          Row({ space: 8 }) {
            Button(this.duplexBusy ? '结束中…' : '结束全双工语音')
              .fontSize(11)
              .fontColor(Theme.ERROR)
              .backgroundColor('#FFFFFF')
              .border({ width: 1, color: 'rgba(239,68,68,0.35)' })
              .borderRadius(10)
              .height(30)
              .enabled(!this.duplexBusy)
              .onClick((): void => {
                this.stopDuplex();
              })
          }
          .width('100%')
        }

        Text(this.recHint)
          .fontSize(11)
          .fontColor(Theme.TEXT_SECONDARY)
          .width('100%')
          .maxLines(1)
          .textOverflow({ overflow: TextOverflow.Ellipsis })
        Row({ space: 6 }) {
          Text(this.duplexStatus)
            .fontSize(11)
            .fontColor(this.duplexStatusIsError() ? Theme.ERROR : Theme.TEXT_SECONDARY)
            .layoutWeight(1)
            .maxLines(1)
            .textOverflow({ overflow: TextOverflow.Ellipsis })
        }
        .width('100%')
        if (this.duplexError.length > 0) {
          Text(this.duplexError)
            .fontSize(11)
            .fontColor(Theme.ERROR)
            .width('100%')
            .maxLines(1)
            .textOverflow({ overflow: TextOverflow.Ellipsis })
        }
        if (this.duplexReply.length > 0 || this.duplexPartial.length > 0) {
          Text(`语音回答字幕：${this.duplexPartial.length > 0 ? this.duplexPartial : this.duplexReply}`)
            .fontSize(12)
            .fontColor(Theme.TEXT_PRIMARY)
            .width('100%')
            .maxLines(1)
            .textOverflow({ overflow: TextOverflow.Ellipsis })
        }
        Text('语音输出不使用系统 TTS：整理后的文字交给已有豆包全双工实时模型说出（需配置 API Key 与网络，失败如实提示）；模型回复文本会自动生成整句手语并在 3D 数字人上演示。')
          .fontSize(10)
          .fontColor(Theme.TEXT_TERTIARY)
          .width('100%')
          .maxLines(1)
          .textOverflow({ overflow: TextOverflow.Ellipsis })
      }
      .width('100%')
      .padding(8)
      .backgroundColor(Theme.GLASS_CARD)
      .borderRadius(16)
      .border({ width: 1, color: Theme.GLASS_BORDER })
    }
    .width('100%')
    .height('100%')
  }

  build() {
    Column({ space: 8 }) {
      // 顶部栏（全屏舞台时隐藏）
      if (!this.avatarFullscreen) {
        Row({ space: 10 }) {
          Button('返回')
            .fontSize(13)
            .height(34)
            .fontColor(Theme.TEXT_PRIMARY)
            .backgroundColor('rgba(255,255,255,0.8)')
            .border({ width: 1, color: Theme.GLASS_BORDER })
            .borderRadius(12)
            .onClick((): void => {
              this.onClose();
            })
          Column({ space: 1 }) {
            Text('手语交流')
              .fontSize(21)
              .fontWeight(FontWeight.Bold)
              .fontColor(Theme.TEXT_PRIMARY)
            Text('3D 数字人手语演示 · 手语识别 → 文字（词典驱动，辅助沟通，重要事项请人工确认）')
              .fontSize(10)
              .fontColor(Theme.TEXT_SECONDARY)
              .maxLines(1)
              .textOverflow({ overflow: TextOverflow.Ellipsis })
          }
          .alignItems(HorizontalAlign.Start)
          .layoutWeight(1)
        }
        .width('100%')
        .padding({ top: 6 })

        this.tabBar()
      }

      Stack() {
        Column() {
          this.avatarTab()
        }
        .width('100%')
        .height('100%')
        .visibility(this.tab === 0 ? Visibility.Visible : Visibility.None)

        Column() {
          this.signToTextTab()
        }
        .width('100%')
        .height('100%')
        .visibility(this.tab === 1 ? Visibility.Visible : Visibility.None)
      }
      .width('100%')
      .layoutWeight(1)
    }
    .width('100%')
    .height('100%')
    .padding(this.avatarFullscreen
      ? { left: 0, right: 0, top: 0, bottom: 0 }
      : { left: 12, right: 12, top: 8, bottom: 8 })
    .backgroundColor(this.avatarFullscreen ? '#05070D' : Theme.BG_DEEP)
    .expandSafeArea([SafeAreaType.SYSTEM], [SafeAreaEdge.TOP, SafeAreaEdge.BOTTOM])
    .onAreaChange((_oldValue: Area, newValue: Area): void => {
      const h: number = parseFloat(newValue.height.toString());
      if (!isNaN(h) && h > 0) {
        this.pageHeight = h;
      }
    })
  }
}
