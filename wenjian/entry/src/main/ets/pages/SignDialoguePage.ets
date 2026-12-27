// 闻简 · 无障碍双向对话增强页（第 26 轮方向 D）
// 目标：与聋哑人面对面交流的增强对话页。
// 三种输入：
//   1) 文字输入：输入框 → 真实大模型 DeepSeekAdapter.chat（带上下文）生成回复；
//   2) 语音输入：复用现有豆包 Seeduplex 全双工实时语音 DuplexRealtimeVoice（说话 → 端到端实时语音回答，
//      回调里拿用户字幕 / 回复字幕），不使用任何 TTS / 系统语音合成；
//   3) 手语输入：复用现有本地手语识别页 rawfile/signweb/index.html（摄像头 + 本地手部模型 + 识别模板），
//      识别出词序列后交真实大模型 DeepSeekAdapter 做语义理解并生成自然语言回复。
// 每个回复：
//   - 写入对话记录（用户输入 + 回复文本）；
//   - POST {犀照后端 base}/sign/lang 把回复文本转为手语语序 gloss（可选请求头 X-Sync-Token）；
//     成功后用 rawfile/signavatar/index.html 的 window.XZSignAvatarMobile.playText(gloss 词序列) 驱动
//     3D 二次元数字人整句手语演示，并显示 gloss 词序列 / 表情提示 / 播放状态；
//     若 /sign/lang 失败或不可达：明确显示错误，并透明回退到本地分词（数字人页面自带词典切分，
//     标注“本地分词，未经大模型语序重组”），不伪造后端成功；
//   - 同时把回复交给全双工实时语音播报（speech_text_buffer.commit，由实时模型语音说出，非 TTS）。
// 说明：本页仅新建，不修改 Index.ets 等任何既有文件；主线程可将本页作为全屏浮层嵌入并传入 onClose。
// 所有失败如实中文提示，不伪造成功。
import { common } from '@kit.AbilityKit';
import { promptAction } from '@kit.ArkUI';
import { BusinessError } from '@kit.BasicServicesKit';
import { http } from '@kit.NetworkKit';
import { webview } from '@kit.ArkWeb';
import { Theme } from '../theme/Theme';
import { PermissionService } from '../common/PermissionService';
import { DeepSeekAdapter, ChatMessage } from '../adapters/DeepSeekAdapter';
import { agentRepo } from '../agent/AgentRepository';
import {
  duplexRealtimeVoice,
  DuplexStartResult,
  DuplexVoiceEvent
} from '../speech/DuplexRealtimeVoice';

const VRM_RAW_PATH: string = 'signavatar/assets/AvatarSample_A.vrm';
const DIALOGUE_SYSTEM_PROMPT: string =
  '你是闻简无障碍双向沟通助手，帮助听障/语障人士与健听人面对面交流。请用简洁、自然、耐心的中文口语回答，' +
  '一次 1 到 3 句，避免生僻词和颜文字，便于手语演示与实时语音播报。不要编造对方没有表达的内容；不清楚时请直接请对方再说一遍。';
const SIGN_USER_PREFIX: string = '对方用手语表达（以下是识别出的手语词序列，按手语语序，可能省略虚词）：';
const SIGN_USER_SUFFIX: string = '。请理解其最可能的含义，并用一句自然的中文直接回应对方。';
const READBACK_PREFIX: string = '请用清晰自然的中文口语，原样说出下面这句话，不要添加、解释或省略：';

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

/** ArkWeb → ArkTS 的桥接对象（识别页 JS 侧调用 window.xzNative.post(type, payloadJson)） */
class SignWebBridge {
  onPost: (type: string, payload: string) => void = (): void => {};

  post(type: string, payload: string): void {
    this.onPost(type, payload);
  }
}

/** 犀照后端 /sign/lang 单条 gloss */
interface LangGlossItem {
  word?: string;
  source?: string;
  type?: string;
  emotion?: string;
}

/** 犀照后端 /sign/lang 响应 */
interface LangResp {
  ok?: boolean;
  gloss?: LangGlossItem[];
  expression?: string;
  summary?: string;
  code?: string;
  message?: string;
}

interface LangReqBody {
  text: string;
}

interface LangHeaders {
  'Content-Type': string;
  'Accept': string;
  'X-Sync-Token'?: string;
}

/** 对话记录条目 */
interface DialogueTurn {
  id: number;
  role: string;   // user | assistant
  source: string; // text | voice | sign
  text: string;
}

@Component
export struct SignDialoguePage {
  /** 关闭回调：由 Index 浮层传入（返回首页） */
  onClose: () => void = (): void => {};
  /** 可选：覆盖 /sign/lang 的后端基础地址；留空时读取 AgentRepository 中配置的犀照后端地址 */
  langBaseOverride: string = '';
  /** 可选：覆盖 /sign/lang 的 X-Sync-Token；留空时读取 AgentRepository 中保存的令牌 */
  langTokenOverride: string = '';

  @State private backendBase: string = '';

  /* ================= 对话状态 ================= */
  @State private dialogue: DialogueTurn[] = [];
  @State private turnSeq: number = 0;
  @State private replyBusy: boolean = false;
  @State private chatStatus: string = '输入文字、开启语音或手语识别即可开始对话';
  @State private chatError: string = '';
  @State private subtitleUser: string = '';
  @State private subtitleAi: string = '';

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
  @State private pageHeight: number = 780;
  private avatarController: webview.WebviewController = new webview.WebviewController();
  private avatarPollTimer: number = -1;
  private vrmBuffer: ArrayBuffer | null = null;
  private vrmLoading: boolean = false;
  private queuedAvatarText: string = '';
  private replyGen: number = 0;
  private lastReplyText: string = '';
  private lastReplyFromBackend: boolean = false;

  /* ================= /sign/lang gloss 状态 ================= */
  @State private langLoading: boolean = false;
  @State private langSource: string = ''; // '' | backend | local
  @State private langWords: string = '';
  @State private langDisplay: string = '';
  @State private expression: string = '';
  @State private langSummary: string = '';
  @State private langError: string = '';
  @State private langNote: string = '';

  /* ================= 文字输入 ================= */
  @State private inputText: string = '';

  /* ================= 全双工语音（非 TTS） ================= */
  @State private duplexRunning: boolean = false;
  @State private duplexBusy: boolean = false;
  @State private duplexStatus: string = '全双工语音：未开启';
  @State private duplexError: string = '';
  @State private userPartial: string = '';
  @State private aiPartial: string = '';
  private readBackPending: boolean = false;

  /* ================= 手语识别（本地网页 + 摄像头） ================= */
  @State private signOpen: boolean = false;
  @State private webMounted: boolean = false;
  @State private webLoaded: boolean = false;
  @State private webStatus: string = '手语识别页未加载';
  @State private webError: string = '';
  @State private webDiagnostic: string = '';
  @State private webCamActive: boolean = false;
  @State private webCamStarting: boolean = false;
  @State private webTemplateCount: number = 0;
  @State private webDictCount: number = 0;
  @State private recText: string = '';
  @State private signHint: string = '';
  private webController: webview.WebviewController = new webview.WebviewController();
  private bridge: SignWebBridge = new SignWebBridge();
  private pollTimer: number = -1;
  private cameraGranted: boolean = false;
  private lastWebPhrase: string = '';
  private lastSignText: string = '';
  private lastSignAt: number = 0;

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
    this.preloadVrm();
    void this.loadBackendConfig();
  }

  aboutToDisappear(): void {
    this.disposed = true;
    this.replyGen++;
    this.stopAvatarPolling();
    if (this.avatarLoaded) {
      this.runAvatarScript('window.XZSignAvatarMobile && window.XZSignAvatarMobile.stop()', 'stopOnExit');
    }
    this.stopWebPolling();
    if (this.webLoaded) {
      this.callWeb('stopCam', '');
    }
    duplexRealtimeVoice.onEvent(null);
    duplexRealtimeVoice.stop();
    this.duplexRunning = false;
    this.duplexBusy = false;
    this.readBackPending = false;
  }

  /* ================= 犀照后端配置（/sign/lang base 与令牌） ================= */

  private async loadBackendConfig(): Promise<void> {
    try {
      const ctx: common.UIAbilityContext = getContext(this) as common.UIAbilityContext;
      await agentRepo.ensureInit(ctx);
    } catch (e) {
      console.error(`[SignDialogue] agentRepo init 异常：${this.errText(e as Object)}`);
    }
    if (this.disposed) {
      return;
    }
    let base: string = this.langBaseOverride.trim();
    if (base.length === 0) {
      base = agentRepo.getConfig().baseUrl.trim();
    }
    this.backendBase = base.replace(/\/+$/, '');
  }

  private errText(e: Object): string {
    if (e instanceof Error) {
      return e.message.length > 0 ? e.message : e.name;
    }
    if (typeof e === 'string') {
      return e as string;
    }
    try {
      return JSON.stringify(e);
    } catch (err) {
      return '未知错误';
    }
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
          console.error(`[SignDialogue] 预加载 VRM 失败：${JSON.stringify(err)}`);
          return;
        }
        if (data !== undefined && data !== null && data.byteLength > 0) {
          this.vrmBuffer = data.buffer.slice(data.byteOffset, data.byteOffset + data.byteLength);
          console.info(`[SignDialogue] VRM 预加载完成 ${data.byteLength} bytes`);
        }
      });
    } catch (e) {
      this.vrmLoading = false;
      console.error(`[SignDialogue] 预加载 VRM 异常：${this.errText(e as Object)}`);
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
        console.info(`[SignDialogue] VRM 同步读取完成 ${data.byteLength} bytes`);
        return this.vrmBuffer;
      }
    } catch (e) {
      console.error(`[SignDialogue] 同步读取 VRM 失败：${this.errText(e as Object)}`);
    }
    return null;
  }

  private interceptAvatarRequest(event: OnInterceptRequestEvent): WebResourceResponse | null {
    try {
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
        return resp;
      }
    } catch (e) {
      console.error(`[SignDialogue] onInterceptRequest 异常：${this.errText(e as Object)}`);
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
          if (this.avatarReady && this.queuedAvatarText.length > 0) {
            const q: string = this.queuedAvatarText;
            this.queuedAvatarText = '';
            this.playAvatarText(q, this.lastReplyFromBackend);
          }
        });
    } catch (e) {
      console.error(`[SignDialogue] pollAvatarState: ${this.errText(e as Object)}`);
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
      this.avatarSpeed = st.speed;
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
    if (status === 'loading') {
      this.avatarStatus = '3D 数字人模型加载中…';
    } else if (status === 'ready') {
      this.avatarStatus = '数字人就绪，可演示手语';
    } else if (status === 'playing') {
      const w: string = word.length > 0 ? word : '…';
      this.avatarStatus = `正在演示手语：${w}（${idx}/${total}）`;
    } else if (status === 'done') {
      this.avatarStatus = skippedStr.length > 0 ? `演示完成（已跳过：${skippedStr}）` : '演示完成';
    } else if (status === 'error') {
      this.avatarStatus = '演示出错';
    } else {
      this.avatarStatus = '3D 数字人状态未知';
    }
  }

  private runAvatarScript(script: string, tag: string): void {
    if (!this.avatarLoaded) {
      return;
    }
    try {
      this.avatarController.runJavaScript(script, (err: BusinessError, result: string): void => {
        if (err) {
          console.error(`[SignDialogue] ${tag} err: ${JSON.stringify(err)}`);
          return;
        }
        const r: string = result !== undefined && result !== null ? result : '';
        if (r.length > 0 && r !== 'started' && r !== 'stopped' && r !== 'ok') {
          console.warn(`[SignDialogue] ${tag} result: ${r}`);
        }
      });
    } catch (e) {
      console.error(`[SignDialogue] ${tag} exception: ${this.errText(e as Object)}`);
    }
  }

  /** 驱动 3D 数字人播放一段手语文本（gloss 词序列或本地分词文本） */
  private playAvatarText(text: string, fromBackend: boolean): void {
    const t: string = text.trim();
    if (t.length === 0) {
      return;
    }
    this.lastReplyFromBackend = fromBackend;
    if (!this.avatarLoaded || !this.avatarReady) {
      this.queuedAvatarText = t;
      this.avatarStatus = '3D 数字人尚未就绪，手语已排队，就绪后自动播放';
      return;
    }
    this.queuedAvatarText = '';
    const textJson: string = JSON.stringify(t);
    const script: string = `(function(){try{if(!window.XZSignAvatarMobile)return 'missing';`
      + `window.XZSignAvatarMobile.playText(${textJson},{speed:1.0});return 'started';}`
      + `catch(e){return 'error:'+String(e&&e.message||e);}})()`;
    this.avatarError = '';
    this.avatarSkipped = '';
    this.runAvatarScript(script, 'playText');
  }

  private replayLastAvatar(): void {
    const reply: string = this.lastReplyText.trim();
    if (reply.length === 0) {
      promptAction.showToast({ message: '暂无可重播的回复' });
      return;
    }
    if (this.langWords.trim().length > 0) {
      this.playAvatarText(this.langWords, this.langSource === 'backend');
    } else {
      this.playAvatarText(reply, false);
    }
  }

  private stopAvatarDemo(): void {
    if (!this.avatarLoaded) {
      promptAction.showToast({ message: '3D 数字人页面尚未加载' });
      return;
    }
    this.queuedAvatarText = '';
    const script: string = `(function(){try{window.XZSignAvatarMobile&&window.XZSignAvatarMobile.stop();return 'stopped';}`
      + `catch(e){return 'error:'+String(e&&e.message||e);}})()`;
    this.runAvatarScript(script, 'stop');
  }

  /** 常规布局下 3D 舞台高度：约占页面高度 40%（至少 240vp、最多 500vp），保证底部输入/发送按钮完整可见；需要更大形象时点「全屏」 */
  private stageHeight(): number {
    const h: number = Math.round(this.pageHeight * 0.44);
    return h < 260 ? 260 : (h > 520 ? 520 : h);
  }

  /** 切换 3D 数字人全屏/还原：全屏时隐藏其余面板并通知页面内隐藏状态条/字幕（由悬浮层接管） */
  private setAvatarFullscreen(on: boolean): void {
    if (this.avatarFullscreen === on) {
      return;
    }
    if (on && this.signOpen) {
      this.closeSignRecognition('已进入全屏，手语识别已关闭');
    }
    this.avatarFullscreen = on;
    const fs: string = on ? 'true' : 'false';
    this.runAvatarScript(`window.XZSignAvatarMobile && window.XZSignAvatarMobile.setFullscreen(${fs})`, 'setFullscreen');
  }

  /* ================= 对话记录 ================= */

  private addTurn(role: string, source: string, text: string): void {
    this.turnSeq++;
    const turn: DialogueTurn = { id: this.turnSeq, role: role, source: source, text: text };
    this.dialogue = this.dialogue.concat([turn]);
    if (this.dialogue.length > 60) {
      this.dialogue = this.dialogue.slice(this.dialogue.length - 60);
    }
    setTimeout((): void => {
      try {
        this.scroller.scrollEdge(Edge.Bottom);
      } catch (e) {
        // 忽略滚动失败
      }
    }, 60);
  }

  private turnRoleLabel(t: DialogueTurn): string {
    if (t.role === 'user') {
      if (t.source === 'voice') {
        return '对方 · 语音';
      }
      if (t.source === 'sign') {
        return '对方 · 手语';
      }
      return '对方 · 文字';
    }
    if (t.source === 'voice') {
      return '助手 · 语音回复';
    }
    if (t.source === 'sign') {
      return '助手 · 回复手语输入';
    }
    return '助手 · 文字回复';
  }

  private clearDialogue(): void {
    this.dialogue = [];
    this.subtitleUser = '';
    this.subtitleAi = '';
    this.userPartial = '';
    this.aiPartial = '';
    this.chatError = '';
    this.chatStatus = '对话记录已清空';
  }

  /** 由当前对话记录构造大模型消息（保留最近 12 条上下文） */
  private buildMessages(): ChatMessage[] {
    const msgs: ChatMessage[] = [];
    const sys: ChatMessage = { role: 'system', content: DIALOGUE_SYSTEM_PROMPT };
    msgs.push(sys);
    const start: number = Math.max(0, this.dialogue.length - 12);
    for (let i: number = start; i < this.dialogue.length; i++) {
      const t: DialogueTurn = this.dialogue[i];
      if (t.role === 'user') {
        const content: string = t.source === 'sign'
          ? `${SIGN_USER_PREFIX}“${t.text}”${SIGN_USER_SUFFIX}` : t.text;
        const msg: ChatMessage = { role: 'user', content: content };
        msgs.push(msg);
      } else {
        const msg: ChatMessage = { role: 'assistant', content: t.text };
        msgs.push(msg);
      }
    }
    return msgs;
  }

  private async askModel(): Promise<string> {
    const adapter: DeepSeekAdapter = DeepSeekAdapter.getInstance();
    if (!adapter.available()) {
      throw new Error('DeepSeek 未配置：请到「设置」填写 DeepSeek API Key');
    }
    const msgs: ChatMessage[] = this.buildMessages();
    return await adapter.chat(msgs);
  }

  /** 文字输入：发送给大模型 */
  private async sendText(): Promise<void> {
    const t: string = this.inputText.trim();
    if (t.length === 0) {
      promptAction.showToast({ message: '请先输入文字' });
      return;
    }
    if (this.disposed) {
      return;
    }
    if (this.replyBusy) {
      promptAction.showToast({ message: '大模型正在回复上一条，请稍候' });
      return;
    }
    this.inputText = '';
    this.subtitleUser = t;
    this.subtitleAi = '';
    this.userPartial = '';
    this.aiPartial = '';
    this.addTurn('user', 'text', t);
    await this.requestModelReply('大模型理解中…', 'text');
  }

  /** 手语识别结果：交大模型语义理解 */
  private async submitSignText(text: string): Promise<void> {
    const t: string = text.trim();
    if (t.length === 0 || this.disposed) {
      return;
    }
    if (this.replyBusy) {
      this.signHint = `模型正忙，暂未发送手语“${t}”，请稍后重试`;
      return;
    }
    this.subtitleUser = `手语：${t}`;
    this.subtitleAi = '';
    this.aiPartial = '';
    this.addTurn('user', 'sign', t);
    await this.requestModelReply('正在理解手语词序列…', 'sign');
  }

  private async requestModelReply(busyText: string, source: string): Promise<void> {
    this.replyBusy = true;
    this.chatError = '';
    this.chatStatus = busyText;
    try {
      const reply: string = await this.askModel();
      if (this.disposed) {
        return;
      }
      const clean: string = reply.trim();
      if (clean.length === 0) {
        this.chatError = '大模型未返回内容（响应为空），请稍后重试';
        this.chatStatus = '大模型无回复';
        return;
      }
      this.chatStatus = '大模型已回复';
      this.deliverReply(clean, source);
    } catch (e) {
      if (!this.disposed) {
        this.chatError = `大模型调用失败：${this.errText(e as Object)}`;
        this.chatStatus = '大模型调用失败';
      }
    } finally {
      this.replyBusy = false;
    }
  }

  /** 统一交付一个回复：入对话记录 + 字幕 + 3D 整句手语（/sign/lang）+ 全双工实时语音播报 */
  private deliverReply(reply: string, source: string): void {
    this.addTurn('assistant', source, reply);
    this.subtitleAi = reply;
    this.aiPartial = '';
    this.lastReplyText = reply;
    void this.startAvatarPipeline(reply);
    if (source === 'text' || source === 'sign') {
      // 不阻塞对话流程：全双工语音播报失败时通过 duplexError 如实显示
      void this.speakReplyViaDuplex(reply);
    }
  }

  /* ================= /sign/lang → gloss → 3D 数字人手语 ================= */

  private emotionLabel(emotion: string | undefined): string {
    if (emotion === undefined || emotion === null) {
      return '';
    }
    if (emotion === 'question') {
      return '疑问';
    }
    if (emotion === 'negation') {
      return '否定';
    }
    if (emotion === 'emphasis') {
      return '强调';
    }
    if (emotion === 'neutral') {
      return '';
    }
    return emotion;
  }

  private typeLabel(type: string | undefined): string {
    if (type === undefined || type === null) {
      return '';
    }
    if (type === 'sign') {
      return '手语';
    }
    if (type === 'fingerspell') {
      return '指拼';
    }
    if (type === 'number') {
      return '数字';
    }
    if (type === 'name') {
      return '专名';
    }
    if (type === 'unknown') {
      return '未知';
    }
    return type;
  }

  private async requestSignLang(text: string): Promise<LangResp | null> {
    let base: string = this.langBaseOverride.trim();
    if (base.length === 0) {
      base = this.backendBase.trim();
    }
    if (base.length === 0) {
      base = agentRepo.getConfig().baseUrl.trim();
    }
    base = base.replace(/\/+$/, '');
    if (base.length === 0) {
      this.langError = 'POST /sign/lang 不可达：未配置犀照后端地址';
      return null;
    }
    const lower: string = base.toLowerCase();
    if (!lower.startsWith('http://') && !lower.startsWith('https://')) {
      this.langError = `POST /sign/lang 不可达：犀照后端地址格式无效（需以 http:// 或 https:// 开头）`;
      return null;
    }
    let token: string = this.langTokenOverride.trim();
    if (token.length === 0) {
      token = agentRepo.getConfig().token.trim();
    }
    const url: string = base + '/sign/lang';
    const reqBody: LangReqBody = { text: text };
    let header: LangHeaders;
    if (token.length > 0) {
      header = {
        'Content-Type': 'application/json',
        'Accept': 'application/json',
        'X-Sync-Token': token
      };
    } else {
      header = { 'Content-Type': 'application/json', 'Accept': 'application/json' };
    }
    const req: http.HttpRequest = http.createHttp();
    try {
      const res: http.HttpResponse = await req.request(url, {
        method: http.RequestMethod.POST,
        header: header,
        extraData: JSON.stringify(reqBody),
        expectDataType: http.HttpDataType.STRING,
        connectTimeout: 8000,
        readTimeout: 15000
      });
      const bodyText: string = typeof res.result === 'string' ? res.result as string : '';
      if (res.responseCode !== 200) {
        const snippet: string = bodyText.length > 0 ? `：${bodyText.substring(0, 120)}` : '';
        const authHint: string = (res.responseCode === 401 || res.responseCode === 403)
          ? '（请检查犀照同步令牌 X-Sync-Token）' : '';
        this.langError = `POST /sign/lang 失败（HTTP ${res.responseCode}）${snippet}${authHint}`;
        return null;
      }
      let parsed: LangResp;
      try {
        parsed = JSON.parse(bodyText) as LangResp;
      } catch (e) {
        this.langError = 'POST /sign/lang 返回非 JSON 内容';
        return null;
      }
      if (parsed.ok !== true) {
        const code: string = parsed.code !== undefined && parsed.code !== null ? parsed.code : '';
        const msg: string = parsed.message !== undefined && parsed.message !== null
          ? parsed.message : '后端返回 ok=false';
        this.langError = `POST /sign/lang 失败：${msg}${code.length > 0 ? `（${code}）` : ''}`;
        return null;
      }
      return parsed;
    } catch (e) {
      this.langError = `POST /sign/lang 不可达：${this.errText(e as Object)}`;
      return null;
    } finally {
      req.destroy();
    }
  }

  /** 回复文本 → /sign/lang gloss → 3D 数字人整句手语（失败透明回退本地分词并标注） */
  private async startAvatarPipeline(reply: string): Promise<void> {
    this.replyGen++;
    const gen: number = this.replyGen;
    this.langLoading = true;
    this.langError = '';
    this.langNote = '';
    this.langSource = '';
    this.langWords = '';
    this.langDisplay = '';
    this.expression = '';
    this.langSummary = '';
    this.lastReplyText = reply;
    this.lastReplyFromBackend = false;
    const resp: LangResp | null = await this.requestSignLang(reply);
    if (this.disposed || gen !== this.replyGen) {
      return;
    }
    let playText: string = '';
    if (resp !== null) {
      const gloss: LangGlossItem[] = resp.gloss !== undefined && resp.gloss !== null ? resp.gloss : [];
      const words: string[] = [];
      const parts: string[] = [];
      for (let i: number = 0; i < gloss.length; i++) {
        const g: LangGlossItem = gloss[i];
        const w: string = g.word !== undefined && g.word !== null ? g.word.trim() : '';
        if (w.length === 0) {
          continue;
        }
        words.push(w);
        const em: string = this.emotionLabel(g.emotion);
        const ty: string = this.typeLabel(g.type);
        const tags: string[] = [];
        if (ty.length > 0) {
          tags.push(ty);
        }
        if (em.length > 0) {
          tags.push(em);
        }
        parts.push(tags.length > 0 ? `${w}〔${tags.join('·')}〕` : w);
      }
      if (words.length > 0) {
        this.langWords = words.join(' ');
        this.langDisplay = parts.join(' ');
        this.expression = resp.expression !== undefined && resp.expression !== null ? resp.expression : '';
        this.langSummary = resp.summary !== undefined && resp.summary !== null ? resp.summary : '';
        this.langSource = 'backend';
        playText = words.join(' ');
        this.lastReplyFromBackend = true;
      } else {
        this.langError = 'POST /sign/lang 返回成功但 gloss 为空（无可演示手语词）';
      }
    }
    if (playText.length === 0) {
      // 透明回退：使用数字人页面自带的本地词典分词（不冒充后端语序结果）
      this.langSource = 'local';
      this.langNote = '本地分词，未经大模型语序重组';
      this.langWords = reply;
      this.langDisplay = reply;
      this.lastReplyFromBackend = false;
      playText = reply;
    }
    this.langLoading = false;
    this.playAvatarText(playText, this.lastReplyFromBackend);
  }

  /* ================= 全双工语音（豆包 Seeduplex，非 TTS） ================= */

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
    if (ev.type === 'user') {
      if (ev.final) {
        const t: string = ev.text.trim();
        this.userPartial = '';
        if (t.length > 0) {
          this.subtitleUser = t;
          this.subtitleAi = '';
          this.readBackPending = false;
          this.addTurn('user', 'voice', t);
        }
      } else if (ev.text.length > 0) {
        this.userPartial = ev.text;
      }
      return;
    }
    if (ev.type === 'assistant') {
      if (ev.final) {
        this.aiPartial += ev.text;
        const t: string = this.aiPartial.trim();
        this.aiPartial = '';
        const wasReadBack: boolean = this.readBackPending;
        this.readBackPending = false;
        if (t.length > 0) {
          this.subtitleAi = t;
          if (!wasReadBack) {
            // 语音输入产生的真实语音回复：入对话记录 + 3D 整句手语（不再次 commitText，避免重复播报）
            this.addTurn('assistant', 'voice', t);
            this.lastReplyText = t;
            void this.startAvatarPipeline(t);
          }
        }
      } else if (ev.text.length > 0) {
        this.aiPartial += ev.text;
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
      this.userPartial = '';
      this.aiPartial = '';
      this.readBackPending = false;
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
    this.duplexStatus = '全双工语音中 · 直接说话即可';
    if (r.warning.length > 0) {
      this.duplexError = r.warning;
    }
    return true;
  }

  private async toggleDuplexVoice(): Promise<void> {
    if (this.disposed) {
      return;
    }
    if (this.duplexRunning) {
      this.duplexBusy = true;
      try {
        await duplexRealtimeVoice.stop();
      } catch (e) {
        console.error(`[SignDialogue] stop duplex: ${this.errText(e as Object)}`);
      }
      this.duplexBusy = false;
      if (this.disposed) {
        return;
      }
      this.duplexRunning = false;
      this.duplexStatus = '全双工语音：已结束';
      this.duplexError = '';
      this.userPartial = '';
      this.aiPartial = '';
      this.readBackPending = false;
      return;
    }
    await this.ensureDuplexStarted();
  }

  /** 用全双工实时语音播报文字/手语输入的回复（实时模型语音，不是 TTS） */
  private async speakReplyViaDuplex(reply: string): Promise<void> {
    if (this.disposed) {
      return;
    }
    const started: boolean = await this.ensureDuplexStarted();
    if (!started || this.disposed) {
      return;
    }
    this.duplexBusy = true;
    this.readBackPending = true;
    const cmd: string = `${READBACK_PREFIX}“${reply}”`;
    const r: DuplexStartResult = await duplexRealtimeVoice.commitText(cmd);
    this.duplexBusy = false;
    if (this.disposed) {
      return;
    }
    if (!r.ok) {
      this.readBackPending = false;
      this.duplexError = r.error;
      this.duplexStatus = '全双工语音：播报失败';
      return;
    }
    this.duplexError = '';
    this.duplexStatus = '正在用实时语音播报回复…';
  }

  /* ================= 手语识别网页（ArkWeb，复用 rawfile/signweb） ================= */

  private async ensureCameraForWeb(): Promise<boolean> {
    try {
      const ctx: common.UIAbilityContext = getContext(this) as common.UIAbilityContext;
      const ok: boolean = await PermissionService.camera(ctx);
      if (this.disposed) {
        return false;
      }
      this.cameraGranted = ok;
      if (!ok) {
        this.webError = '相机权限未授权：请在系统设置中允许「闻简」使用相机后重试';
      }
      return ok;
    } catch (e) {
      console.error(`[SignDialogue] camera permission: ${this.errText(e as Object)}`);
      this.webError = `相机权限检查失败：${this.errText(e as Object)}`;
      return false;
    }
  }

  /** 关闭手语识别：停止轮询、停止摄像头并复位加载状态（卡片卸载后重开时由 onPageEnd 重新加载并启动） */
  private closeSignRecognition(hint: string): void {
    this.signOpen = false;
    this.stopWebPolling();
    if (this.webLoaded) {
      this.callWeb('stopCam', '');
    }
    this.webLoaded = false;
    this.webCamActive = false;
    this.webCamStarting = false;
    this.signHint = hint;
  }

  private async toggleSignRecognition(): Promise<void> {
    if (this.disposed) {
      return;
    }
    if (this.signOpen) {
      this.closeSignRecognition('手语识别已关闭');
      return;
    }
    this.signOpen = true;
    this.webError = '';
    this.signHint = '手语识别开启：识别到稳定词序列后自动交大模型理解';
    if (!this.webMounted) {
      this.webMounted = true;
      this.webLoaded = false;
      this.webStatus = '手语识别页加载中…';
    } else if (this.webLoaded) {
      this.startWebPolling();
    }
    const granted: boolean = await this.ensureCameraForWeb();
    if (this.disposed || !this.signOpen || !granted) {
      return;
    }
    if (this.webLoaded) {
      this.startWebPolling();
      this.callWeb('startCam', '');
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
          console.error(`[SignDialogue] callWeb ${cmd} err: ${JSON.stringify(err)}`);
        }
      });
    } catch (e) {
      console.error(`[SignDialogue] callWeb ${cmd} exception: ${this.errText(e as Object)}`);
    }
  }

  private startWebPolling(): void {
    this.stopWebPolling();
    this.pollTimer = setInterval((): void => {
      this.pollWebState();
    }, 800);
    this.pollWebState();
  }

  private stopWebPolling(): void {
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
          this.webCamStarting = st.camStarting === true;
          this.webTemplateCount = st.templates !== undefined ? st.templates : 0;
          this.webDictCount = st.dictCount !== undefined ? st.dictCount : 0;
          const phrase: string = st.phrase !== undefined ? st.phrase.trim() : '';
          if (phrase.length > 0) {
            this.lastWebPhrase = phrase;
            if (this.recText.length === 0) {
              this.recText = phrase;
            }
          }
        });
    } catch (e) {
      console.error(`[SignDialogue] pollWebState: ${this.errText(e as Object)}`);
    }
  }

  /** 识别出稳定手语词序列：去重后交大模型 */
  private handleSignPhrase(text: string): void {
    const t: string = text.trim();
    if (t.length === 0) {
      return;
    }
    const now: number = Date.now();
    if (t === this.lastSignText && now - this.lastSignAt < 12000) {
      return;
    }
    if (this.replyBusy) {
      this.signHint = `模型正忙，暂未发送手语“${t}”，识别页再次稳定回传时会重试`;
      return;
    }
    this.lastSignText = t;
    this.lastSignAt = now;
    this.recText = t;
    this.signHint = `识别到手语词序列：${t}`;
    void this.submitSignText(t);
  }

  private handleBridge(type: string, payload: string): void {
    if (this.disposed) {
      return;
    }
    if (type === 'recognize') {
      try {
        const p: WebRecognizePayload = JSON.parse(payload) as WebRecognizePayload;
        if (p.text !== undefined && p.text.length > 0) {
          this.handleSignPhrase(p.text);
        }
      } catch (e) {
        console.error(`[SignDialogue] bridge recognize parse: ${this.errText(e as Object)}`);
      }
      return;
    }
    if (type === 'templates') {
      try {
        const p: WebTemplatesPayload = JSON.parse(payload) as WebTemplatesPayload;
        if (p.templates !== undefined && Array.isArray(p.templates)) {
          this.webTemplateCount = p.templates.length;
        }
      } catch (e) {
        console.error(`[SignDialogue] bridge templates parse: ${this.errText(e as Object)}`);
      }
    }
  }

  /* ================= UI 辅助 ================= */

  private subtitleUserLine(): string {
    if (this.userPartial.length > 0) {
      return this.userPartial;
    }
    if (this.subtitleUser.length > 0) {
      return this.subtitleUser;
    }
    return '对方说的话（文字 / 语音字幕 / 手语识别词）将显示在这里';
  }

  private subtitleAiLine(): string {
    if (this.aiPartial.length > 0) {
      return this.aiPartial;
    }
    if (this.subtitleAi.length > 0) {
      return this.subtitleAi;
    }
    return '大模型回复与实时语音字幕将显示在这里';
  }

  private langStatusText(): string {
    if (this.langLoading) {
      return 'POST /sign/lang 语序转换中…';
    }
    if (this.langSource === 'backend') {
      return '手语语序：犀照后端 /sign/lang';
    }
    if (this.langSource === 'local') {
      return '手语语序：本地分词（未经大模型语序重组）';
    }
    return '手语语序：等待回复';
  }

  private avatarBadge(): string {
    if (this.avatarPlaying) {
      return '演示中';
    }
    if (this.avatarReady) {
      return '就绪';
    }
    return this.avatarLoaded ? '加载中' : '未加载';
  }

  /* ================= UI ================= */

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
            console.info(`[SignDialogueAvatar] ${msg}`);
            if (event.message.getMessageLevel() === MessageLevel.Error) {
              this.avatarDiag = msg.length > 120 ? msg.substring(0, 120) : msg;
            }
          } catch (e) {
            console.error(`[SignDialogue] onConsole: ${this.errText(e as Object)}`);
          }
          return false;
        })
        .onErrorReceive((event: OnErrorReceiveEvent): void => {
          try {
            const info: string = event.error.getErrorInfo();
            const code: number = event.error.getErrorCode();
            console.error(`[SignDialogueAvatar] onErrorReceive ${code} ${info}`);
            if (event.request.isMainFrame()) {
              this.avatarError = `3D 页面加载失败（${code}）：${info}`;
            }
          } catch (e) {
            console.error(`[SignDialogue] onErrorReceive: ${this.errText(e as Object)}`);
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
      // 顶部悬浮控制条：还原 + 状态 + 手语识别 + 停止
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
        Text(`${this.avatarBadge()} · ${this.avatarStatus}`)
          .fontSize(11)
          .fontColor(this.avatarError.length > 0 ? '#FCA5A5' : '#CBD5E1')
          .layoutWeight(1)
          .maxLines(1)
          .textOverflow({ overflow: TextOverflow.Ellipsis })
        Button('手语识别')
          .fontSize(12)
          .fontColor('#F8FAFC')
          .backgroundColor(this.signOpen ? Theme.ERROR : 'rgba(124,92,255,0.92)')
          .borderRadius(10)
          .height(32)
          .padding({ left: 10, right: 10 })
          .onClick((): void => {
            this.setAvatarFullscreen(false);
            void this.toggleSignRecognition();
          })
        Button('停止')
          .fontSize(12)
          .fontColor(this.avatarPlaying ? '#FCA5A5' : '#64748B')
          .backgroundColor('rgba(30,41,59,0.88)')
          .border({ width: 1, color: 'rgba(148,163,184,0.35)' })
          .borderRadius(10)
          .height(32)
          .padding({ left: 10, right: 10 })
          .enabled(this.avatarPlaying)
          .onClick((): void => {
            this.stopAvatarDemo();
          })
      }
      .width('100%')
      .padding({ left: 10, right: 10, top: 8, bottom: 6 })
      .backgroundColor('rgba(5,8,16,0.6)')

      Blank()

      // 底部悬浮区：大字幕 + 手语进度 + 错误提示 + 输入条
      Column({ space: 5 }) {
        Text(this.subtitleUserLine())
          .fontSize(14)
          .fontWeight(FontWeight.Medium)
          .fontColor(this.userPartial.length > 0 || this.subtitleUser.length > 0 ? '#67E8F9' : '#64748B')
          .width('100%')
          .maxLines(2)
          .textOverflow({ overflow: TextOverflow.Ellipsis })
        Text(this.subtitleAiLine())
          .fontSize(16)
          .fontWeight(FontWeight.Medium)
          .fontColor(this.aiPartial.length > 0 || this.subtitleAi.length > 0 ? '#F8FAFC' : '#64748B')
          .width('100%')
          .maxLines(3)
          .textOverflow({ overflow: TextOverflow.Ellipsis })
        if (this.avatarWord.length > 0 || this.avatarDesc.length > 0 || this.avatarTotal > 0) {
          Text(`${this.avatarTotal > 0 ? `${this.avatarIndex}/${this.avatarTotal} · ` : ''}${this.avatarWord.length > 0 ? this.avatarWord : '…'}${this.avatarDesc.length > 0 ? ' · ' + this.avatarDesc : ''}`)
            .fontSize(11)
            .fontColor('#94A3B8')
            .width('100%')
            .maxLines(1)
            .textOverflow({ overflow: TextOverflow.Ellipsis })
        }
        if (this.langDisplay.length > 0) {
          Text(`手语词序列：${this.langDisplay}`)
            .fontSize(11)
            .fontColor('#CBD5E1')
            .width('100%')
            .maxLines(2)
            .textOverflow({ overflow: TextOverflow.Ellipsis })
        }
        if (this.chatError.length > 0) {
          Text(this.chatError)
            .fontSize(11)
            .fontColor('#FCA5A5')
            .width('100%')
            .maxLines(2)
            .textOverflow({ overflow: TextOverflow.Ellipsis })
        }
        if (this.langError.length > 0) {
          Text(this.langError)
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
        if (this.duplexError.length > 0) {
          Text(this.duplexError)
            .fontSize(11)
            .fontColor('#FCA5A5')
            .width('100%')
            .maxLines(2)
            .textOverflow({ overflow: TextOverflow.Ellipsis })
        }
        Row({ space: 6 }) {
          TextInput({ placeholder: '输入文字，例如：你好，需要什么帮助？', text: this.inputText })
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
          Button(this.replyBusy ? '回复中…' : '发送')
            .fontSize(13)
            .fontWeight(FontWeight.Medium)
            .fontColor('#FFFFFF')
            .backgroundColor(Theme.QUANTUM_BLUE)
            .borderRadius(12)
            .height(40)
            .padding({ left: 12, right: 12 })
            .enabled(!this.replyBusy && this.inputText.trim().length > 0)
            .onClick((): void => {
              void this.sendText();
            })
          Button('重播手语')
            .fontSize(12)
            .fontColor('#E2E8F0')
            .backgroundColor('rgba(30,41,59,0.88)')
            .border({ width: 1, color: 'rgba(148,163,184,0.35)' })
            .borderRadius(12)
            .height(40)
            .padding({ left: 10, right: 10 })
            .onClick((): void => {
              this.replayLastAvatar();
            })
        }
        .width('100%')
        .alignItems(VerticalAlign.Center)
        Row({ space: 6 }) {
          Button(this.duplexRunning ? '结束语音输入' : (this.duplexBusy ? '连接中…' : '全双工语音'))
            .fontSize(12)
            .fontWeight(FontWeight.Medium)
            .fontColor('#FFFFFF')
            .backgroundColor(this.duplexRunning ? Theme.ERROR : Theme.ENERGY_CYAN)
            .borderRadius(12)
            .height(36)
            .padding({ left: 12, right: 12 })
            .enabled(!this.duplexBusy)
            .onClick((): void => {
              void this.toggleDuplexVoice();
            })
          Text(this.duplexStatus)
            .fontSize(10)
            .fontColor(this.duplexStatusIsError() ? '#FCA5A5' : '#94A3B8')
            .layoutWeight(1)
            .maxLines(1)
            .textOverflow({ overflow: TextOverflow.Ellipsis })
        }
        .width('100%')
        .alignItems(VerticalAlign.Center)
      }
      .width('100%')
      .padding({ left: 10, right: 10, top: 8, bottom: 10 })
      .backgroundColor('rgba(5,8,16,0.72)')
    }
    .width('100%')
    .height('100%')
  }

  @Builder
  subtitleCard() {
    Column({ space: 5 }) {
      Row({ space: 6 }) {
        Text(this.avatarBadge())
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

      // 当前字幕：对方
      Text(this.subtitleUserLine())
        .fontSize(14)
        .fontWeight(FontWeight.Medium)
        .fontColor(this.userPartial.length > 0 || this.subtitleUser.length > 0
          ? Theme.TEXT_PRIMARY : Theme.TEXT_TERTIARY)
        .width('100%')
        .padding(8)
        .backgroundColor('#FFFFFF')
        .borderRadius(10)
        .border({ width: 1, color: Theme.GLASS_BORDER })
        .maxLines(3)
        .textOverflow({ overflow: TextOverflow.Ellipsis })

      // 当前字幕：助手回复
      Text(this.subtitleAiLine())
        .fontSize(15)
        .fontWeight(FontWeight.Medium)
        .fontColor(this.aiPartial.length > 0 || this.subtitleAi.length > 0
          ? Theme.TEXT_PRIMARY : Theme.TEXT_TERTIARY)
        .width('100%')
        .padding(8)
        .backgroundColor('#FFFFFF')
        .borderRadius(10)
        .border({ width: 1, color: 'rgba(47,107,255,0.22)' })
        .maxLines(3)
        .textOverflow({ overflow: TextOverflow.Ellipsis })

      // gloss 词序列 / 表情提示 / 播放状态
      Row({ space: 6 }) {
        Text(this.langStatusText())
          .fontSize(10)
          .fontColor(this.langError.length > 0 ? Theme.ERROR : Theme.TEXT_SECONDARY)
          .layoutWeight(1)
          .maxLines(1)
          .textOverflow({ overflow: TextOverflow.Ellipsis })
        Button('重播手语')
          .fontSize(10)
          .fontColor(Theme.TEXT_PRIMARY)
          .backgroundColor('#FFFFFF')
          .border({ width: 1, color: Theme.GLASS_BORDER })
          .borderRadius(9)
          .height(26)
          .padding({ left: 8, right: 8 })
          .onClick((): void => {
            this.replayLastAvatar();
          })
        Button('停止')
          .fontSize(10)
          .fontColor(this.avatarPlaying ? Theme.ERROR : Theme.TEXT_TERTIARY)
          .backgroundColor('#FFFFFF')
          .border({ width: 1, color: Theme.GLASS_BORDER })
          .borderRadius(9)
          .height(26)
          .padding({ left: 8, right: 8 })
          .enabled(this.avatarPlaying)
          .onClick((): void => {
            this.stopAvatarDemo();
          })
      }
      .width('100%')
      .alignItems(VerticalAlign.Center)

      if (this.langDisplay.length > 0) {
        Text(`手语词序列：${this.langDisplay}`)
          .fontSize(11)
          .fontColor(Theme.TEXT_PRIMARY)
          .width('100%')
          .maxLines(3)
          .textOverflow({ overflow: TextOverflow.Ellipsis })
      }
      if (this.expression.length > 0) {
        Text(`表情提示：${this.expression}`)
          .fontSize(11)
          .fontColor(Theme.ACCENT_PURPLE)
          .width('100%')
          .maxLines(2)
          .textOverflow({ overflow: TextOverflow.Ellipsis })
      }
      if (this.langSummary.length > 0) {
        Text(`语义摘要：${this.langSummary}`)
          .fontSize(11)
          .fontColor(Theme.TEXT_SECONDARY)
          .width('100%')
          .maxLines(2)
          .textOverflow({ overflow: TextOverflow.Ellipsis })
      }
      if (this.langNote.length > 0) {
        Text(this.langNote)
          .fontSize(10)
          .fontColor(Theme.WARNING)
          .width('100%')
          .maxLines(1)
          .textOverflow({ overflow: TextOverflow.Ellipsis })
      }
      if (this.langError.length > 0) {
        Text(this.langError)
          .fontSize(11)
          .fontColor(Theme.ERROR)
          .width('100%')
          .maxLines(3)
          .textOverflow({ overflow: TextOverflow.Ellipsis })
      }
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
        Text(`已跳过（未收录/无拼音，不伪造）：${this.avatarSkipped}`)
          .fontSize(11)
          .fontColor(Theme.WARNING)
          .width('100%')
          .maxLines(2)
          .textOverflow({ overflow: TextOverflow.Ellipsis })
      }
      if (this.avatarDiag.length > 0) {
        Text(`页面：${this.avatarDiag}`)
          .fontSize(9)
          .fontColor(Theme.WARNING)
          .width('100%')
          .maxLines(2)
          .textOverflow({ overflow: TextOverflow.Ellipsis })
      }
    }
    .width('100%')
    .padding(8)
    .backgroundColor(Theme.GLASS_CARD)
    .borderRadius(14)
    .border({ width: 1, color: Theme.GLASS_BORDER })
  }

  @Builder
  inputCard() {
    Column({ space: 6 }) {
      TextArea({ placeholder: '输入想说的话，例如：你好，请问需要什么帮助？', text: this.inputText })
        .fontSize(15)
        .height(60)
        .backgroundColor('#FFFFFF')
        .borderRadius(12)
        .border({ width: 1, color: Theme.GLASS_BORDER })
        .onChange((value: string): void => {
          this.inputText = value;
        })
      Row({ space: 6 }) {
        Button(this.replyBusy && !this.duplexRunning ? '回复中…' : '发送')
          .fontSize(13)
          .fontWeight(FontWeight.Medium)
          .fontColor('#FFFFFF')
          .backgroundColor(Theme.QUANTUM_BLUE)
          .borderRadius(12)
          .height(38)
          .layoutWeight(1)
          .enabled(!this.replyBusy && this.inputText.trim().length > 0)
          .onClick((): void => {
            void this.sendText();
          })
        Button(this.duplexRunning ? '结束语音输入' : (this.duplexBusy ? '连接中…' : '全双工语音'))
          .fontSize(12)
          .fontWeight(FontWeight.Medium)
          .fontColor('#FFFFFF')
          .backgroundColor(this.duplexRunning ? Theme.ERROR : Theme.ENERGY_CYAN)
          .borderRadius(12)
          .height(38)
          .layoutWeight(1)
          .enabled(!this.duplexBusy)
          .onClick((): void => {
            void this.toggleDuplexVoice();
          })
        Button(this.signOpen ? '关闭手语识别' : '手语识别')
          .fontSize(12)
          .fontWeight(FontWeight.Medium)
          .fontColor('#FFFFFF')
          .backgroundColor(this.signOpen ? Theme.ERROR : Theme.ACCENT_PURPLE)
          .borderRadius(12)
          .height(38)
          .layoutWeight(1)
          .onClick((): void => {
            void this.toggleSignRecognition();
          })
      }
      .width('100%')

      Text(this.chatStatus)
        .fontSize(11)
        .fontColor(Theme.TEXT_SECONDARY)
        .width('100%')
        .maxLines(1)
        .textOverflow({ overflow: TextOverflow.Ellipsis })
      if (this.chatError.length > 0) {
        Text(this.chatError)
          .fontSize(11)
          .fontColor(Theme.ERROR)
          .width('100%')
          .maxLines(3)
          .textOverflow({ overflow: TextOverflow.Ellipsis })
      }
      Text(this.duplexStatus)
        .fontSize(11)
        .fontColor(this.duplexStatusIsError() ? Theme.ERROR : Theme.TEXT_SECONDARY)
        .width('100%')
        .maxLines(2)
        .textOverflow({ overflow: TextOverflow.Ellipsis })
      if (this.duplexError.length > 0) {
        Text(this.duplexError)
          .fontSize(11)
          .fontColor(Theme.ERROR)
          .width('100%')
          .maxLines(2)
          .textOverflow({ overflow: TextOverflow.Ellipsis })
      }
      Text(`全双工语音由豆包实时模型直接语音应答（不使用系统 TTS）· 犀照后端：${this.backendBase.length > 0 ? this.backendBase : '未配置'}`)
        .fontSize(10)
        .fontColor(Theme.TEXT_TERTIARY)
        .width('100%')
        .maxLines(2)
        .textOverflow({ overflow: TextOverflow.Ellipsis })
    }
    .width('100%')
    .padding(10)
    .backgroundColor(Theme.GLASS_CARD)
    .borderRadius(16)
    .border({ width: 1, color: Theme.GLASS_BORDER })
  }

  @Builder
  signCard() {
    Column({ space: 4 }) {
      Row({ space: 6 }) {
        Text('手语识别（本地网页 · 摄像头）')
          .fontSize(12)
          .fontWeight(FontWeight.Medium)
          .fontColor(Theme.TEXT_PRIMARY)
        Blank()
        Text(this.webCamActive ? '摄像头运行中' : (this.webLoaded ? (this.webCamStarting ? '摄像头启动中…' : '已加载 · 摄像头未启动') : this.webStatus))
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
        ? `词典 ${this.webDictCount} 词 · 已校准模板 ${this.webTemplateCount} 个${this.webTemplateCount === 0 ? '（未校准手势模板：可直接文字/语音交流，或在下方识别页校准）' : ''}`
        : this.webStatus)
        .fontSize(10)
        .fontColor(Theme.TEXT_SECONDARY)
        .width('100%')
        .maxLines(2)
        .textOverflow({ overflow: TextOverflow.Ellipsis })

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
            this.webLoaded = false;
            this.stopWebPolling();
            this.webStatus = '手语识别页加载中…';
          })
          .onPageEnd((event: OnPageEndEvent): void => {
            if (this.disposed) {
              return;
            }
            this.webLoaded = true;
            this.webStatus = '手语识别页已加载';
            if (this.signOpen) {
              this.startWebPolling();
              if (this.cameraGranted) {
                this.callWeb('startCam', '');
              }
            }
          })
          .onConsole((event: OnConsoleEvent): boolean => {
            try {
              const msg: string = event.message.getMessage();
              console.info(`[SignDialogueSignWeb] ${msg}`);
              if (event.message.getMessageLevel() === MessageLevel.Error) {
                this.webDiagnostic = msg.length > 120 ? msg.substring(0, 120) : msg;
              }
            } catch (e) {
              console.error(`[SignDialogue] onConsole: ${this.errText(e as Object)}`);
            }
            return false;
          })
          .onErrorReceive((event: OnErrorReceiveEvent): void => {
            try {
              const info: string = event.error.getErrorInfo();
              const code: number = event.error.getErrorCode();
              console.error(`[SignDialogueSignWeb] onErrorReceive ${code} ${info}`);
              if (event.request.isMainFrame()) {
                this.webError = `手语识别页加载失败（${code}）：${info}`;
              }
            } catch (e) {
              console.error(`[SignDialogue] onErrorReceive: ${this.errText(e as Object)}`);
            }
          })
          .onPermissionRequest((event: OnPermissionRequestEvent): void => {
            if (event) {
              try {
                event.request.grant(event.request.getAccessibleResource());
              } catch (e) {
                console.error(`[SignDialogue] grant web permission: ${this.errText(e as Object)}`);
              }
            }
          })
          .width('100%')
          .height(240)
          .borderRadius(12)
          .border({ width: 1, color: Theme.GLASS_BORDER })
          .backgroundColor('#F5F7FB')
      }

      if (this.recText.length > 0) {
        Text(`最近识别词序列：${this.recText}`)
          .fontSize(11)
          .fontColor(Theme.TEXT_PRIMARY)
          .width('100%')
          .maxLines(2)
          .textOverflow({ overflow: TextOverflow.Ellipsis })
      }
      if (this.signHint.length > 0) {
        Text(this.signHint)
          .fontSize(10)
          .fontColor(Theme.TEXT_SECONDARY)
          .width('100%')
          .maxLines(2)
          .textOverflow({ overflow: TextOverflow.Ellipsis })
      }
    }
    .width('100%')
    .padding(8)
    .backgroundColor(Theme.GLASS_CARD)
    .borderRadius(14)
    .border({ width: 1, color: Theme.GLASS_BORDER })
  }

  @Builder
  dialogueCard() {
    Column({ space: 6 }) {
      Row({ space: 6 }) {
        Text(`对话记录（${this.dialogue.length}）`)
          .fontSize(12)
          .fontWeight(FontWeight.Medium)
          .fontColor(Theme.TEXT_PRIMARY)
        Blank()
        Button('清空记录')
          .fontSize(10)
          .fontColor(Theme.TEXT_SECONDARY)
          .backgroundColor('#FFFFFF')
          .border({ width: 1, color: Theme.GLASS_BORDER })
          .borderRadius(9)
          .height(26)
          .padding({ left: 8, right: 8 })
          .enabled(this.dialogue.length > 0)
          .onClick((): void => {
            this.clearDialogue();
          })
      }
      .width('100%')
      .alignItems(VerticalAlign.Center)

      if (this.dialogue.length === 0) {
        Text('暂无对话。输入文字点击「发送」、开启「语音输入（全双工）」直接说话，或开启「手语识别」让数字人理解对方手语。')
          .fontSize(11)
          .fontColor(Theme.TEXT_TERTIARY)
          .width('100%')
          .lineHeight(17)
      } else {
        ForEach(this.dialogue, (item: DialogueTurn) => {
          Column({ space: 2 }) {
            Text(this.turnRoleLabel(item))
              .fontSize(10)
              .fontColor(item.role === 'user' ? Theme.ENERGY_CYAN : Theme.QUANTUM_BLUE)
              .width('100%')
            Text(item.text)
              .fontSize(14)
              .fontColor(Theme.TEXT_PRIMARY)
              .width('100%')
              .maxLines(6)
              .textOverflow({ overflow: TextOverflow.Ellipsis })
          }
          .width('100%')
          .padding(8)
          .backgroundColor(item.role === 'user' ? '#F0FDFA' : '#EEF4FF')
          .borderRadius(10)
          .border({ width: 1, color: item.role === 'user' ? 'rgba(6,182,212,0.25)' : 'rgba(47,107,255,0.22)' })
        }, (item: DialogueTurn) => item.id.toString())
      }
    }
    .width('100%')
    .padding(10)
    .backgroundColor(Theme.GLASS_CARD)
    .borderRadius(16)
    .border({ width: 1, color: Theme.GLASS_BORDER })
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
            Text('无障碍双向对话')
              .fontSize(21)
              .fontWeight(FontWeight.Bold)
              .fontColor(Theme.TEXT_PRIMARY)
            Text('手语 / 语音 / 文字输入 → 大模型理解 → 3D 数字人整句手语 + 全双工实时语音 + 字幕（辅助沟通，重要事项请人工确认）')
              .fontSize(10)
              .fontColor(Theme.TEXT_SECONDARY)
              .maxLines(2)
              .textOverflow({ overflow: TextOverflow.Ellipsis })
          }
          .alignItems(HorizontalAlign.Start)
          .layoutWeight(1)
        }
        .width('100%')
        .padding({ top: 6 })
      }

      Scroll(this.scroller) {
        Column({ space: 8 }) {
          this.avatarStage()
          if (!this.avatarFullscreen) {
            this.subtitleCard()
            this.inputCard()
            if (this.signOpen) {
              this.signCard()
            }
            this.dialogueCard()
          }
        }
        .width('100%')
        .padding({ bottom: this.avatarFullscreen ? 0 : 16 })
      }
      .width('100%')
      .layoutWeight(1)
      .scrollBar(this.avatarFullscreen ? BarState.Off : BarState.Auto)
      .edgeEffect(this.avatarFullscreen ? EdgeEffect.None : EdgeEffect.Spring)
      .enableScrollInteraction(!this.avatarFullscreen)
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
