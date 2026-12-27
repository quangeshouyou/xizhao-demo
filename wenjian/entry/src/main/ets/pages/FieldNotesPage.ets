// 现场快速笔录：案号/位置 + 正文 + 语音实时转写 + 现场拍照/选图 + 本地草稿持久化 + 上传犀照（真实接口）。
// 语音复用项目 SpeechAdapter（独立会话）+ MicCapturer；文字/图片复用 UploadService + AgentClient 的 /ingest/file。
// 所有失败均如实提示，不伪造成功；页面由 Index 以全屏浮层方式打开（与 AccessibilityPage 相同）。
import { common, Permissions, abilityAccessCtrl } from '@kit.AbilityKit';
import { preferences } from '@kit.ArkData';
import { promptAction } from '@kit.ArkUI';
import { util } from '@kit.ArkTS';
import { geoLocationManager } from '@kit.LocationKit';
import { Theme } from '../theme/Theme';
import { PermissionService } from '../common/PermissionService';
import { SpeechAdapter } from '../speech/SpeechAdapter';
import { micCapturer } from '../speech/MicCapturer';
import { uploadService } from '../agent/UploadService';
import { agentRepo } from '../agent/AgentRepository';
import { agentClient } from '../agent/AgentClient';
import { AgentConfig, agentErrorMessage, AgentIngestFile } from '../agent/AgentTypes';
import { RecognitionEvent } from '../data/Models';

const STORE_NAME: string = 'field_notes_store';
const KEY_DRAFTS: string = 'drafts';
const MAX_IMAGES: number = 9;

/** 本地草稿（持久化到 preferences） */
interface FieldDraft {
  id: string;
  createdAt: number;
  updatedAt: number;
  caseNo: string;
  location: string;
  body: string;
  voiceText: string;
  images: string[];
}

function pad2(n: number): string {
  return n < 10 ? `0${n}` : `${n}`;
}

function formatTime(ts: number): string {
  const d: Date = new Date(ts);
  return `${d.getFullYear()}-${pad2(d.getMonth() + 1)}-${pad2(d.getDate())} ${pad2(d.getHours())}:${pad2(d.getMinutes())}:${pad2(d.getSeconds())}`;
}

function safeFileName(raw: string): string {
  let out: string = '';
  for (let i: number = 0; i < raw.length && out.length < 24; i++) {
    const ch: string = raw.charAt(i);
    const ok: boolean = (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'z') ||
      (ch >= 'A' && ch <= 'Z') || ch === '_' || ch === '-';
    out += ok ? ch : '_';
  }
  return out.length > 0 ? out : 'fieldnote';
}

function backendLabel(backend: string): string {
  if (backend === 'doubao') {
    return '豆包流式';
  }
  if (backend === 'deepseek') {
    return 'DeepSeek 分段';
  }
  if (backend === 'core_speech_kit' || backend === 'sherpa_onnx') {
    return '端侧离线引擎';
  }
  if (backend === 'unavailable') {
    return '不可用';
  }
  return backend;
}

@Component
export struct FieldNotesPage {
  /** 关闭回调：由 Index 浮层传入（返回首页） */
  onClose: () => void = (): void => {};

  @State private drafts: FieldDraft[] = [];
  @State private currentId: string = '';
  @State private caseNo: string = '';
  @State private location: string = '';
  @State private body: string = '';
  @State private voiceText: string = '';
  @State private images: string[] = [];

  @State private voiceRunning: boolean = false;
  @State private voiceBusy: boolean = false;
  @State private voiceStatus: string = '语音转写：未开始';
  @State private voiceError: string = '';
  @State private voicePartial: string = '';

  @State private locBusy: boolean = false;
  @State private locStatus: string = '';

  @State private photoBusy: boolean = false;
  @State private photoMsg: string = '';

  @State private saveBusy: boolean = false;
  @State private saveMsg: string = '';

  @State private uploadBusy: boolean = false;
  @State private uploadStatus: string = '';
  @State private uploadDetail: string[] = [];

  @State private xzStatus: string = '读取配置中…';
  @State private xzBase: string = '';
  @State private xzTokenSet: boolean = false;
  @State private pingBusy: boolean = false;
  @State private pingMsg: string = '';

  private store: preferences.Preferences | null = null;
  private voiceSession: SpeechAdapter | null = null;
  private voiceOwnsMic: boolean = false;
  private voiceGen: number = 0;
  private disposed: boolean = false;
  private scroller: Scroller = new Scroller();

  aboutToAppear(): void {
    this.disposed = false;
    void this.initPage();
  }

  aboutToDisappear(): void {
    this.disposed = true;
    this.voiceGen++;
    const session: SpeechAdapter | null = this.voiceSession;
    this.voiceSession = null;
    if (session !== null) {
      session.stop().catch((e: Object): void => {
        console.error(`[FieldNotes] voice stop: ${JSON.stringify(e)}`);
      });
    }
    if (this.voiceOwnsMic) {
      this.voiceOwnsMic = false;
      micCapturer.stop().catch((e: Object): void => {
        console.error(`[FieldNotes] mic stop: ${JSON.stringify(e)}`);
      });
    }
    this.voiceRunning = false;
  }

  private async initPage(): Promise<void> {
    const ctx: common.UIAbilityContext = getContext(this) as common.UIAbilityContext;
    await this.ensureStore();
    await this.loadDrafts();
    try {
      await agentRepo.ensureInit(ctx);
    } catch (e) {
      console.error(`[FieldNotes] agentRepo init: ${JSON.stringify(e)}`);
    }
    if (!this.disposed) {
      this.refreshXizhaoStatus();
    }
  }

  private async ensureStore(): Promise<boolean> {
    if (this.store !== null) {
      return true;
    }
    try {
      const ctx: common.UIAbilityContext = getContext(this) as common.UIAbilityContext;
      this.store = await preferences.getPreferences(ctx, STORE_NAME);
      return true;
    } catch (e) {
      console.error(`[FieldNotes] open store failed: ${JSON.stringify(e)}`);
      this.saveMsg = '本地存储初始化失败，草稿可能无法保存';
      return false;
    }
  }

  /* ================= 持久化草稿 ================= */

  private async loadDrafts(): Promise<void> {
    if (this.store === null) {
      return;
    }
    try {
      const json: string = await this.store.get(KEY_DRAFTS, '[]') as string;
      const parsed: FieldDraft[] = JSON.parse(json) as FieldDraft[];
      if (Array.isArray(parsed)) {
        this.drafts = parsed;
      } else {
        this.drafts = [];
      }
    } catch (e) {
      console.error(`[FieldNotes] load drafts failed: ${JSON.stringify(e)}`);
      this.drafts = [];
      this.saveMsg = '读取本地草稿失败，已显示为空列表';
    }
  }

  private async persistDrafts(list: FieldDraft[]): Promise<boolean> {
    const ready: boolean = await this.ensureStore();
    if (!ready || this.store === null) {
      return false;
    }
    try {
      await this.store.put(KEY_DRAFTS, JSON.stringify(list));
      await this.store.flush();
      return true;
    } catch (e) {
      console.error(`[FieldNotes] persist drafts failed: ${JSON.stringify(e)}`);
      return false;
    }
  }

  private hasContent(): boolean {
    return this.body.trim().length > 0 || this.voiceText.trim().length > 0 || this.images.length > 0 ||
      this.caseNo.trim().length > 0 || this.location.trim().length > 0;
  }

  private async saveDraft(): Promise<void> {
    if (this.saveBusy) {
      return;
    }
    if (!this.hasContent()) {
      promptAction.showToast({ message: '请先填写案号、位置、笔录正文或添加图片后再保存' });
      return;
    }
    this.saveBusy = true;
    try {
      const now: number = Date.now();
      const oldId: string = this.currentId;
      let created: number = now;
      const nextList: FieldDraft[] = [];
      let found: boolean = false;
      for (const d of this.drafts) {
        if (oldId.length > 0 && d.id === oldId) {
          created = d.createdAt;
          found = true;
        } else {
          nextList.push(d);
        }
      }
      const id: string = oldId.length > 0 ? oldId : `fn_${now}_${Math.floor(Math.random() * 900 + 100)}`;
      const draft: FieldDraft = {
        id: id,
        createdAt: created,
        updatedAt: now,
        caseNo: this.caseNo.trim(),
        location: this.location.trim(),
        body: this.body,
        voiceText: this.voiceText,
        images: this.images.slice()
      };
      nextList.unshift(draft);
      nextList.sort((a: FieldDraft, b: FieldDraft): number => b.updatedAt - a.updatedAt);
      const ok: boolean = await this.persistDrafts(nextList);
      if (this.disposed) {
        return;
      }
      if (ok) {
        this.drafts = nextList;
        this.currentId = id;
        this.saveMsg = `草稿已保存：${formatTime(now)}`;
        promptAction.showToast({ message: found ? '草稿已更新' : '草稿已保存' });
      } else {
        this.saveMsg = '草稿保存失败：本地存储不可用';
        promptAction.showToast({ message: '草稿保存失败' });
      }
    } finally {
      this.saveBusy = false;
    }
  }

  private async deleteDraft(id: string): Promise<void> {
    if (this.saveBusy) {
      return;
    }
    const nextList: FieldDraft[] = this.drafts.filter((d: FieldDraft): boolean => d.id !== id);
    this.saveBusy = true;
    try {
      const ok: boolean = await this.persistDrafts(nextList);
      if (this.disposed) {
        return;
      }
      if (ok) {
        this.drafts = nextList;
        if (this.currentId === id) {
          this.currentId = '';
        }
        this.saveMsg = '已删除本地草稿';
        promptAction.showToast({ message: '已删除草稿' });
      } else {
        this.saveMsg = '删除失败：本地存储不可用';
        promptAction.showToast({ message: '删除失败' });
      }
    } finally {
      this.saveBusy = false;
    }
  }

  private openDraft(d: FieldDraft): void {
    this.stopVoice();
    this.currentId = d.id;
    this.caseNo = d.caseNo;
    this.location = d.location;
    this.body = d.body;
    this.voiceText = d.voiceText;
    this.images = Array.isArray(d.images) ? d.images.slice() : [];
    this.voiceError = '';
    this.voiceStatus = '语音转写：未开始';
    this.uploadStatus = '';
    this.uploadDetail = [];
    this.photoMsg = d.images.length > 0 ? `已载入 ${d.images.length} 张图片` : '';
    this.locStatus = '';
    this.saveMsg = `已打开草稿：${formatTime(d.updatedAt)}`;
    try {
      this.scroller.scrollTo({ xOffset: 0, yOffset: 0, animation: { duration: 220, curve: Curve.EaseOut } });
    } catch (e) {
      // 未挂载时忽略
    }
  }

  private newDraft(): void {
    this.stopVoice();
    this.currentId = '';
    this.caseNo = '';
    this.location = '';
    this.body = '';
    this.voiceText = '';
    this.images = [];
    this.voiceError = '';
    this.voicePartial = '';
    this.voiceStatus = '语音转写：未开始';
    this.locStatus = '';
    this.photoMsg = '';
    this.uploadStatus = '';
    this.uploadDetail = [];
    this.saveMsg = '已新建空白笔录（未保存）';
  }

  private draftPreview(d: FieldDraft): string {
    const b: string = d.body.trim();
    if (b.length > 0) {
      return b.length > 60 ? `${b.substring(0, 60)}…` : b;
    }
    const v: string = d.voiceText.trim();
    if (v.length > 0) {
      return `[语音] ${v.length > 54 ? v.substring(0, 54) + '…' : v}`;
    }
    if (d.images.length > 0) {
      return `[图片 ${d.images.length} 张]`;
    }
    return '（无正文）';
  }

  /* ================= 犀照连接状态 ================= */

  private refreshXizhaoStatus(): void {
    const cfg: AgentConfig = agentRepo.getConfig();
    this.xzBase = cfg.baseUrl.trim();
    this.xzTokenSet = cfg.token.trim().length > 0;
    if (this.xzBase.length === 0) {
      this.xzStatus = '未配置';
    } else {
      this.xzStatus = `已配置 ${this.xzBase}${this.xzTokenSet ? '' : '（未填同步令牌）'}`;
    }
  }

  private async pingXizhao(): Promise<void> {
    if (this.pingBusy) {
      return;
    }
    this.pingBusy = true;
    this.pingMsg = '正在检测连接…';
    try {
      const cfg: AgentConfig = agentRepo.getConfig();
      if (cfg.baseUrl.trim().length === 0) {
        this.pingMsg = '未配置犀照地址';
        return;
      }
      const r = await agentClient.ping(cfg);
      this.pingMsg = r.ok ? `连接正常：${r.detail}` : '连接异常';
    } catch (e) {
      this.pingMsg = `连接失败：${agentErrorMessage(e)}`;
    } finally {
      this.pingBusy = false;
    }
  }

  /* ================= 位置 ================= */

  private async fetchLocation(): Promise<void> {
    if (this.locBusy) {
      return;
    }
    this.locBusy = true;
    this.locStatus = '正在请求位置权限并定位…';
    try {
      const ctx: common.UIAbilityContext = getContext(this) as common.UIAbilityContext;
      const at: abilityAccessCtrl.AtManager = abilityAccessCtrl.createAtManager();
      const perms: Permissions[] = ['ohos.permission.APPROXIMATELY_LOCATION', 'ohos.permission.LOCATION'];
      const res = await at.requestPermissionsFromUser(ctx, perms);
      const granted: boolean = res.authResults.length > 0 && res.authResults[0] === 0;
      if (!granted) {
        this.locStatus = '未授权位置权限：请手动填写现场位置';
        promptAction.showToast({ message: '未授权位置权限，请手动填写位置' });
        return;
      }
      let coordText: string = '';
      let acc: number = 0;
      let fromCache: boolean = false;
      try {
        const req: geoLocationManager.CurrentLocationRequest = { maxAccuracy: 100, timeoutMs: 6000 };
        const loc: geoLocationManager.Location = await geoLocationManager.getCurrentLocation(req);
        if (loc.latitude !== undefined && loc.longitude !== undefined) {
          coordText = `${loc.latitude.toFixed(6)}, ${loc.longitude.toFixed(6)}`;
          acc = loc.accuracy ?? 0;
        }
      } catch (e1) {
        console.warn(`[FieldNotes] getCurrentLocation failed: ${JSON.stringify(e1)}`);
      }
      if (coordText.length === 0) {
        try {
          const last: geoLocationManager.Location = geoLocationManager.getLastLocation();
          if (last.latitude !== undefined && last.longitude !== undefined) {
            coordText = `${last.latitude.toFixed(6)}, ${last.longitude.toFixed(6)}`;
            acc = last.accuracy ?? 0;
            fromCache = true;
          }
        } catch (e2) {
          console.warn(`[FieldNotes] getLastLocation failed: ${JSON.stringify(e2)}`);
        }
      }
      if (this.disposed) {
        return;
      }
      if (coordText.length === 0) {
        this.locStatus = '定位失败（室内或定位服务未开启），请手动填写位置';
        promptAction.showToast({ message: '未能获取定位，请手动填写位置' });
        return;
      }
      const coord: string = `坐标 ${coordText}（±${Math.round(acc)}m）`;
      const cur: string = this.location.trim();
      if (cur.length === 0) {
        this.location = coord;
      } else if (cur.indexOf(coordText) < 0) {
        this.location = `${cur}；${coord}`;
      }
      this.locStatus = `${fromCache ? '已获取最近一次缓存坐标' : '已获取真实坐标'}（±${Math.round(acc)}m，可继续手动补充地址）`;
    } catch (e) {
      this.locStatus = `获取位置失败：${agentErrorMessage(e)}，请手动填写位置`;
    } finally {
      this.locBusy = false;
    }
  }

  /* ================= 语音转写（真实 SpeechAdapter） ================= */

  private releaseVoice(): void {
    const session: SpeechAdapter | null = this.voiceSession;
    this.voiceSession = null;
    this.voiceGen++;
    if (session !== null) {
      session.stop().catch((e: Object): void => {
        console.error(`[FieldNotes] release voice: ${JSON.stringify(e)}`);
      });
    }
    if (this.voiceOwnsMic) {
      this.voiceOwnsMic = false;
      micCapturer.stop().catch((e: Object): void => {
        console.error(`[FieldNotes] release mic: ${JSON.stringify(e)}`);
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
        this.voiceError = '麦克风正被其他功能占用（如会议录音），请先停止后再开始语音转写';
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
            this.voiceText = this.voiceText.length > 0 ? `${this.voiceText}\n${t}` : t;
          }
          this.voicePartial = '';
        },
        onVad: (): void => {},
        onError: (code: number, message: string): void => {
          if (gen !== this.voiceGen) {
            return;
          }
          const prevOwnMic: boolean = this.voiceOwnsMic;
          this.releaseVoice();
          if (!this.disposed) {
            this.voiceError = `${message}`;
            this.voiceStatus = `语音转写不可用（${code}）`;
            console.error(`[FieldNotes] voice error ${code}: ${message}, mic=${prevOwnMic}`);
          }
        },
        onBackend: (backend: string): void => {
          if (gen === this.voiceGen && !this.disposed) {
            this.voiceStatus = `识别后端：${backendLabel(backend)}`;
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
          // 具体错误已由 onError 上报；这里兜底避免“看似在运行”
          this.releaseVoice();
          if (this.voiceError.length === 0) {
            this.voiceError = '语音识别引擎不可用：请检查豆包/端侧配置与网络';
            this.voiceStatus = '语音转写：不可用';
          }
        } else {
          this.voiceRunning = true;
          this.voiceStatus = `正在聆听（${backendLabel(backend)}）…`;
        }
      }
    } catch (e) {
      if (!this.disposed) {
        const msg: string = agentErrorMessage(e);
        this.releaseVoice();
        this.voiceError = `语音启动失败：${msg}`;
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
      console.error(`[FieldNotes] stop voice: ${JSON.stringify(e)}`);
    }
    if (this.voiceOwnsMic) {
      this.voiceOwnsMic = false;
      try {
        await micCapturer.stop();
      } catch (e) {
        console.error(`[FieldNotes] stop mic: ${JSON.stringify(e)}`);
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

  private appendVoiceToBody(): void {
    const t: string = this.voiceText.trim();
    if (t.length === 0) {
      promptAction.showToast({ message: '暂无语音转写内容' });
      return;
    }
    const cur: string = this.body.trim();
    this.body = cur.length > 0 ? `${cur}\n${t}` : t;
    promptAction.showToast({ message: '已追加到笔录正文' });
  }

  /* ================= 拍照 / 选图 ================= */

  private addImage(uri: string): boolean {
    if (this.images.indexOf(uri) >= 0) {
      this.photoMsg = '该图片已在列表中';
      return false;
    }
    if (this.images.length >= MAX_IMAGES) {
      this.photoMsg = `最多添加 ${MAX_IMAGES} 张图片`;
      promptAction.showToast({ message: `最多添加 ${MAX_IMAGES} 张图片` });
      return false;
    }
    const next: string[] = this.images.slice();
    next.push(uri);
    this.images = next;
    return true;
  }

  private removeImage(uri: string): void {
    const next: string[] = this.images.filter((u: string): boolean => u !== uri);
    this.images = next;
    this.photoMsg = next.length > 0 ? `已移除 1 张，剩余 ${next.length} 张` : '已移除全部图片';
  }

  private async capturePhoto(): Promise<void> {
    if (this.photoBusy) {
      return;
    }
    this.photoBusy = true;
    this.photoMsg = '';
    try {
      const ctx: common.UIAbilityContext = getContext(this) as common.UIAbilityContext;
      const granted: boolean = await PermissionService.camera(ctx);
      if (this.disposed) {
        return;
      }
      if (!granted) {
        this.photoMsg = '未授权相机权限，已回退到选择图片';
        await this.pickPhotoInner(true);
        return;
      }
      let uri: string = '';
      try {
        uri = await uploadService.capturePhoto(ctx);
      } catch (e) {
        if (!this.disposed) {
          this.photoMsg = `拍照失败：${agentErrorMessage(e)}，已回退到选择图片`;
          await this.pickPhotoInner(true);
        }
        return;
      }
      if (this.disposed) {
        return;
      }
      if (uri.length === 0) {
        this.photoMsg = '已取消拍照';
        return;
      }
      if (this.addImage(uri)) {
        this.photoMsg = `已拍照并添加（共 ${this.images.length} 张）`;
      }
    } catch (e) {
      if (!this.disposed) {
        this.photoMsg = `拍照异常：${agentErrorMessage(e)}`;
      }
    } finally {
      this.photoBusy = false;
    }
  }

  private async pickPhoto(): Promise<void> {
    if (this.photoBusy) {
      return;
    }
    this.photoBusy = true;
    this.photoMsg = '';
    try {
      await this.pickPhotoInner(false);
    } finally {
      this.photoBusy = false;
    }
  }

  private async pickPhotoInner(fallback: boolean): Promise<void> {
    try {
      const ctx: common.UIAbilityContext = getContext(this) as common.UIAbilityContext;
      const uri: string = await uploadService.pickPhoto(ctx);
      if (this.disposed) {
        return;
      }
      if (uri.length === 0) {
        if (!fallback) {
          this.photoMsg = '未选择图片';
        }
        return;
      }
      if (this.addImage(uri)) {
        this.photoMsg = `已添加所选图片（共 ${this.images.length} 张）`;
      }
    } catch (e) {
      if (!this.disposed) {
        const msg: string = agentErrorMessage(e);
        const hint: string = msg.toLowerCase().indexOf('permission') >= 0 || msg.indexOf('201') >= 0
          ? '（请在系统设置中允许本应用访问照片）' : '';
        this.photoMsg = `打开相册失败：${msg}${hint}`;
      }
    }
  }

  /* ================= 提交到犀照（真实 /ingest/file） ================= */

  private buildNoteText(stamp: string): string {
    const lines: string[] = [];
    lines.push('现场快速笔录');
    lines.push(`生成时间：${stamp}`);
    lines.push(`案号：${this.caseNo.trim().length > 0 ? this.caseNo.trim() : '（未填写）'}`);
    lines.push(`现场位置：${this.location.trim().length > 0 ? this.location.trim() : '（未填写）'}`);
    lines.push('');
    lines.push('【笔录正文】');
    lines.push(this.body.trim().length > 0 ? this.body.trim() : '（无）');
    if (this.voiceText.trim().length > 0) {
      lines.push('');
      lines.push('【语音转写】');
      lines.push(this.voiceText.trim());
    }
    return lines.join('\n');
  }

  private async submitToXizhao(): Promise<void> {
    if (this.uploadBusy) {
      return;
    }
    if (this.body.trim().length === 0 && this.voiceText.trim().length === 0 && this.images.length === 0) {
      promptAction.showToast({ message: '请先填写笔录正文、语音转写或添加图片' });
      return;
    }
    this.uploadBusy = true;
    this.uploadDetail = [];
    this.uploadStatus = '正在读取犀照配置…';
    const logs: string[] = [];
    try {
      const ctx: common.UIAbilityContext = getContext(this) as common.UIAbilityContext;
      await agentRepo.ensureInit(ctx);
      if (this.disposed) {
        return;
      }
      this.refreshXizhaoStatus();
      const cfg: AgentConfig = agentRepo.getConfig();
      const base: string = cfg.baseUrl.trim();
      if (base.length === 0) {
        this.uploadStatus = '未配置犀照地址：请先在「设置 → 同步与令牌」填写并保存';
        return;
      }
      if (cfg.token.trim().length === 0) {
        this.uploadStatus = '未配置同步令牌（X-Sync-Token）：请在「设置 → 同步与令牌」填写并保存';
        return;
      }
      const ingestBase: string = uploadService.getIngestBaseUrl();
      const now: number = Date.now();
      const stamp: string = formatTime(now);
      const caseId: string = this.caseNo.trim().length > 0 ? this.caseNo.trim() : `fieldnote_${now}`;
      logs.push(`犀照地址：${base}`);
      logs.push(`入库服务：${ingestBase}`);
      logs.push(`案件标识：${caseId}`);

      let textOk: number = 0;
      let textFail: number = 0;
      const bodyT: string = this.body.trim();
      const voiceT: string = this.voiceText.trim();
      if (bodyT.length > 0 || voiceT.length > 0) {
        this.uploadStatus = '正在上传笔录文本…';
        const text: string = this.buildNoteText(stamp);
        const bytes: Uint8Array = new util.TextEncoder().encodeInto(text);
        const ab: ArrayBuffer = new ArrayBuffer(bytes.length);
        new Uint8Array(ab).set(bytes);
        const fname: string = this.caseNo.trim().length > 0
          ? `现场笔录_${safeFileName(this.caseNo.trim())}_${now}.txt` : `现场笔录_${now}.txt`;
        try {
          const file: AgentIngestFile = await agentClient.ingestUpload(cfg, ingestBase, caseId, fname, ab);
          if (file.error.length > 0) {
            textFail++;
            logs.push(`文本：后端返回错误 - ${file.error}`);
          } else {
            textOk++;
            const title: string = file.title.length > 0 ? file.title : fname;
            logs.push(`文本：入库成功（${title}${file.id.length > 0 ? '，ID ' + file.id : ''}）`);
          }
        } catch (e) {
          textFail++;
          logs.push(`文本：上传失败 - ${agentErrorMessage(e)}`);
        }
      }

      let imgOk: number = 0;
      let imgFail: number = 0;
      for (let i: number = 0; i < this.images.length; i++) {
        if (this.disposed) {
          return;
        }
        this.uploadStatus = `正在上传图片 ${i + 1}/${this.images.length}…`;
        const fallbackName: string = `field_photo_${i + 1}.jpg`;
        try {
          const picked = uploadService.readUpload(this.images[i], fallbackName);
          const name: string = picked.name.length > 0 ? picked.name : fallbackName;
          const file: AgentIngestFile = await agentClient.ingestUpload(cfg, ingestBase, caseId, name, picked.data);
          if (file.error.length > 0) {
            imgFail++;
            logs.push(`图片${i + 1}：后端返回错误 - ${file.error}`);
          } else {
            imgOk++;
            const title: string = file.title.length > 0 ? file.title : name;
            logs.push(`图片${i + 1}：入库成功（${title}${file.id.length > 0 ? '，ID ' + file.id : ''}）`);
          }
        } catch (e) {
          imgFail++;
          logs.push(`图片${i + 1}：上传失败 - ${agentErrorMessage(e)}`);
        }
      }
      if (this.disposed) {
        return;
      }
      this.uploadDetail = logs;
      const okCount: number = textOk + imgOk;
      const failCount: number = textFail + imgFail;
      const parts: string[] = [];
      if (textOk + textFail > 0) {
        parts.push(textOk > 0 ? '文本已入库' : '文本入库失败');
      }
      if (imgOk + imgFail > 0) {
        parts.push(`${imgOk}/${this.images.length} 张图片入库成功`);
      }
      if (failCount === 0) {
        this.uploadStatus = `提交成功：${parts.join('，')}（案件标识 ${caseId}）`;
        promptAction.showToast({ message: '已提交到犀照' });
      } else if (okCount > 0) {
        this.uploadStatus = `部分成功：${parts.join('，')}，失败 ${failCount} 项（见下方详情）`;
        promptAction.showToast({ message: '部分内容提交失败，请查看详情' });
      } else {
        this.uploadStatus = `提交失败：${parts.join('，')}（见下方详情）`;
        promptAction.showToast({ message: '提交到犀照失败' });
      }
    } catch (e) {
      if (!this.disposed) {
        const msg: string = agentErrorMessage(e);
        logs.push(`异常：${msg}`);
        this.uploadDetail = logs;
        this.uploadStatus = `提交失败：${msg}`;
        promptAction.showToast({ message: '提交到犀照失败' });
      }
    } finally {
      this.uploadBusy = false;
    }
  }

  private uploadStatusColor(): string {
    const s: string = this.uploadStatus;
    if (s.indexOf('提交成功') >= 0) {
      return Theme.SUCCESS;
    }
    if (s.indexOf('失败') >= 0 || s.indexOf('未配置') >= 0 || s.indexOf('部分成功') >= 0) {
      return Theme.ERROR;
    }
    return Theme.TEXT_SECONDARY;
  }

  /* ================= UI ================= */

  build() {
    Column({ space: 10 }) {
      // 顶部栏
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
          Text('现场快速笔录')
            .fontSize(22)
            .fontWeight(FontWeight.Bold)
            .fontColor(Theme.TEXT_PRIMARY)
          Text('拍照 · 语音转写 · 位置 · 本地草稿 · 提交犀照')
            .fontSize(10)
            .fontColor(Theme.TEXT_SECONDARY)
            .maxLines(1)
            .textOverflow({ overflow: TextOverflow.Ellipsis })
        }
        .alignItems(HorizontalAlign.Start)
        .layoutWeight(1)
      }
      .width('100%')
      .padding({ top: 8 })

      // 顶部状态
      Column({ space: 4 }) {
        Row({ space: 8 }) {
          Text(`本地草稿 ${this.drafts.length} 条`)
            .fontSize(11)
            .fontColor(Theme.TEXT_PRIMARY)
            .fontWeight(FontWeight.Medium)
          Text(this.currentId.length > 0 ? '正在编辑已有草稿' : '正在新建笔录')
            .fontSize(10)
            .fontColor(Theme.TEXT_TERTIARY)
          Blank()
        }
        .width('100%')

        Row({ space: 8 }) {
          Circle({ width: 7, height: 7 })
            .fill(this.xzBase.length === 0 ? Theme.WARNING : (this.xzTokenSet ? Theme.SUCCESS : Theme.WARNING))
          Text(`犀照：${this.xzStatus}`)
            .fontSize(11)
            .fontColor(Theme.TEXT_SECONDARY)
            .layoutWeight(1)
            .maxLines(2)
            .textOverflow({ overflow: TextOverflow.Ellipsis })
          Button(this.pingBusy ? '检测中…' : '检测连接')
            .fontSize(11)
            .height(28)
            .fontColor(Theme.QUANTUM_BLUE)
            .backgroundColor('#FFFFFF')
            .border({ width: 1, color: Theme.GLASS_BORDER })
            .borderRadius(10)
            .enabled(!this.pingBusy && this.xzBase.length > 0)
            .onClick((): void => {
              void this.pingXizhao();
            })
        }
        .width('100%')

        if (this.pingMsg.length > 0) {
          Text(this.pingMsg)
            .fontSize(10)
            .fontColor(this.pingMsg.indexOf('失败') >= 0 ? Theme.ERROR : Theme.TEXT_SECONDARY)
            .width('100%')
        }
      }
      .width('100%')
      .padding(10)
      .backgroundColor(Theme.GLASS_STRONG)
      .borderRadius(14)
      .border({ width: 1, color: Theme.GLASS_BORDER })

      Scroll(this.scroller) {
        Column({ space: 12 }) {
          // 案件与位置
          Column({ space: 8 }) {
            Text('案件与现场位置')
              .fontSize(13)
              .fontWeight(FontWeight.Medium)
              .fontColor(Theme.TEXT_PRIMARY)
              .width('100%')
            TextInput({ placeholder: '案号 / 案件ID（可空）', text: this.caseNo })
              .fontSize(15)
              .height(44)
              .backgroundColor('#FFFFFF')
              .borderRadius(12)
              .border({ width: 1, color: Theme.GLASS_BORDER })
              .onChange((value: string): void => {
                this.caseNo = value;
              })
            Row({ space: 8 }) {
              TextInput({ placeholder: '现场位置（可手填）', text: this.location })
                .fontSize(15)
                .height(44)
                .layoutWeight(1)
                .backgroundColor('#FFFFFF')
                .borderRadius(12)
                .border({ width: 1, color: Theme.GLASS_BORDER })
                .onChange((value: string): void => {
                  this.location = value;
                })
              Button(this.locBusy ? '定位中…' : '获取位置')
                .fontSize(13)
                .fontWeight(FontWeight.Medium)
                .fontColor('#FFFFFF')
                .height(44)
                .backgroundColor(Theme.ENERGY_CYAN)
                .borderRadius(12)
                .enabled(!this.locBusy)
                .onClick((): void => {
                  void this.fetchLocation();
                })
            }
            .width('100%')
            if (this.locStatus.length > 0) {
              Text(this.locStatus)
                .fontSize(10)
                .fontColor(this.locStatus.indexOf('失败') >= 0 || this.locStatus.indexOf('未授权') >= 0
                  ? Theme.ERROR : Theme.TEXT_SECONDARY)
                .width('100%')
            }
          }
          .width('100%')
          .padding(12)
          .backgroundColor(Theme.GLASS_CARD)
          .borderRadius(18)
          .border({ width: 1, color: Theme.GLASS_BORDER })

          // 笔录正文
          Column({ space: 8 }) {
            Row() {
              Text('笔录正文')
                .fontSize(13)
                .fontWeight(FontWeight.Medium)
                .fontColor(Theme.TEXT_PRIMARY)
              Blank()
              Text(`${this.body.length} 字`)
                .fontSize(10)
                .fontColor(Theme.TEXT_TERTIARY)
            }
            .width('100%')
            TextArea({ placeholder: '在此输入现场笔录内容，或使用下方语音转写…', text: this.body })
              .fontSize(18)
              .fontColor(Theme.TEXT_PRIMARY)
              .constraintSize({ minHeight: 170 })
              .backgroundColor('#FFFFFF')
              .borderRadius(12)
              .border({ width: 1, color: Theme.GLASS_BORDER })
              .onChange((value: string): void => {
                this.body = value;
              })
          }
          .width('100%')
          .padding(12)
          .backgroundColor(Theme.GLASS_CARD)
          .borderRadius(18)
          .border({ width: 1, color: Theme.GLASS_BORDER })

          // 语音转写
          Column({ space: 8 }) {
            Text('语音实时转写')
              .fontSize(13)
              .fontWeight(FontWeight.Medium)
              .fontColor(Theme.TEXT_PRIMARY)
              .width('100%')
            Flex({ wrap: FlexWrap.Wrap, justifyContent: FlexAlign.Start, alignItems: ItemAlign.Center }) {
              Button(this.voiceRunning ? '停止语音转写' : (this.voiceBusy ? '处理中…' : '开始语音转写'))
                .fontSize(14)
                .fontWeight(FontWeight.Medium)
                .fontColor('#FFFFFF')
                .backgroundColor(this.voiceRunning ? Theme.ERROR : Theme.QUANTUM_BLUE)
                .borderRadius(14)
                .height(40)
                .margin({ right: 8, bottom: 8 })
                .enabled(!this.voiceBusy || this.voiceRunning)
                .onClick((): void => {
                  if (this.voiceRunning) {
                    void this.stopVoice();
                  } else {
                    void this.startVoice();
                  }
                })
              if (this.voiceText.trim().length > 0) {
                Button('转写追加到正文')
                  .fontSize(13)
                  .fontColor(Theme.TEXT_PRIMARY)
                  .backgroundColor('#FFFFFF')
                  .border({ width: 1, color: Theme.GLASS_BORDER })
                  .borderRadius(14)
                  .height(40)
                  .margin({ right: 8, bottom: 8 })
                  .onClick((): void => {
                    this.appendVoiceToBody();
                  })
                Button('清空转写')
                  .fontSize(13)
                  .fontColor(Theme.TEXT_SECONDARY)
                  .backgroundColor('#FFFFFF')
                  .border({ width: 1, color: Theme.GLASS_BORDER })
                  .borderRadius(14)
                  .height(40)
                  .margin({ right: 8, bottom: 8 })
                  .onClick((): void => {
                    this.voiceText = '';
                  })
              }
            }
            .width('100%')

            Row({ space: 6 }) {
              Circle({ width: 7, height: 7 })
                .fill(this.voiceRunning ? Theme.SUCCESS : (this.voiceError.length > 0 ? Theme.ERROR : Theme.TEXT_TERTIARY))
              Text(this.voiceStatus)
                .fontSize(11)
                .fontColor(this.voiceError.length > 0 ? Theme.ERROR : Theme.TEXT_SECONDARY)
                .layoutWeight(1)
            }
            .width('100%')

            if (this.voiceError.length > 0) {
              Text(this.voiceError)
                .fontSize(11)
                .fontColor(Theme.ERROR)
                .width('100%')
            }
            if (this.voicePartial.length > 0) {
              Text(`识别中：${this.voicePartial}`)
                .fontSize(13)
                .fontColor(Theme.QUANTUM_BLUE)
                .width('100%')
            }
            TextArea({ placeholder: '语音转写结果（可手动修改）', text: this.voiceText })
              .fontSize(15)
              .constraintSize({ minHeight: 90 })
              .backgroundColor('#FFFFFF')
              .borderRadius(12)
              .border({ width: 1, color: Theme.GLASS_BORDER })
              .onChange((value: string): void => {
                this.voiceText = value;
              })
            Text('语音仅做识别转写（不使用 TTS）；需配置豆包或端侧引擎并授予麦克风权限，失败会如实提示。')
              .fontSize(10)
              .fontColor(Theme.TEXT_TERTIARY)
              .width('100%')
          }
          .width('100%')
          .padding(12)
          .backgroundColor(Theme.GLASS_CARD)
          .borderRadius(18)
          .border({ width: 1, color: Theme.GLASS_BORDER })

          // 拍照 / 选图
          Column({ space: 8 }) {
            Row() {
              Text('现场图片')
                .fontSize(13)
                .fontWeight(FontWeight.Medium)
                .fontColor(Theme.TEXT_PRIMARY)
              Blank()
              Text(`${this.images.length}/${MAX_IMAGES} 张`)
                .fontSize(10)
                .fontColor(Theme.TEXT_TERTIARY)
            }
            .width('100%')
            Row({ space: 8 }) {
              Button(this.photoBusy ? '处理中…' : '拍照')
                .fontSize(14)
                .fontWeight(FontWeight.Medium)
                .fontColor('#FFFFFF')
                .backgroundColor(Theme.QUANTUM_BLUE)
                .borderRadius(14)
                .height(40)
                .layoutWeight(1)
                .enabled(!this.photoBusy)
                .onClick((): void => {
                  void this.capturePhoto();
                })
              Button('选择图片')
                .fontSize(14)
                .fontColor(Theme.TEXT_PRIMARY)
                .backgroundColor('#FFFFFF')
                .border({ width: 1, color: Theme.GLASS_BORDER })
                .borderRadius(14)
                .height(40)
                .layoutWeight(1)
                .enabled(!this.photoBusy)
                .onClick((): void => {
                  void this.pickPhoto();
                })
            }
            .width('100%')
            if (this.photoMsg.length > 0) {
              Text(this.photoMsg)
                .fontSize(10)
                .fontColor(this.photoMsg.indexOf('失败') >= 0 || this.photoMsg.indexOf('异常') >= 0
                  ? Theme.ERROR : Theme.TEXT_SECONDARY)
                .width('100%')
            }
            if (this.images.length > 0) {
              Flex({ wrap: FlexWrap.Wrap, justifyContent: FlexAlign.Start, alignItems: ItemAlign.Start }) {
                ForEach(this.images, (uri: string, index: number) => {
                  Stack({ alignContent: Alignment.TopEnd }) {
                    Image(uri)
                      .width(84)
                      .height(84)
                      .objectFit(ImageFit.Cover)
                      .borderRadius(10)
                      .backgroundColor(Theme.BG_SOFT)
                    Button('×')
                      .fontSize(12)
                      .fontColor('#FFFFFF')
                      .backgroundColor('rgba(239,68,68,0.9)')
                      .width(22)
                      .height(22)
                      .borderRadius(11)
                      .padding(0)
                      .margin({ top: 3, right: 3 })
                      .onClick((): void => {
                        this.removeImage(uri);
                      })
                  }
                  .width(84)
                  .height(84)
                  .margin({ right: 8, bottom: 8 })
                }, (uri: string, index: number): string => `${uri}_${index}`)
              }
              .width('100%')
            } else {
              Text('尚未添加图片：点击「拍照」调用系统相机，或「选择图片」从相册选取（最多 9 张）。')
                .fontSize(10)
                .fontColor(Theme.TEXT_TERTIARY)
                .width('100%')
            }
          }
          .width('100%')
          .padding(12)
          .backgroundColor(Theme.GLASS_CARD)
          .borderRadius(18)
          .border({ width: 1, color: Theme.GLASS_BORDER })

          // 草稿操作
          Column({ space: 8 }) {
            Text('本地草稿')
              .fontSize(13)
              .fontWeight(FontWeight.Medium)
              .fontColor(Theme.TEXT_PRIMARY)
              .width('100%')
            Row({ space: 8 }) {
              Button(this.saveBusy ? '保存中…' : '保存草稿')
                .fontSize(14)
                .fontWeight(FontWeight.Medium)
                .fontColor('#FFFFFF')
                .backgroundColor(Theme.SUCCESS)
                .borderRadius(14)
                .height(40)
                .layoutWeight(1)
                .enabled(!this.saveBusy)
                .onClick((): void => {
                  void this.saveDraft();
                })
              Button('新建笔录')
                .fontSize(14)
                .fontColor(Theme.TEXT_PRIMARY)
                .backgroundColor('#FFFFFF')
                .border({ width: 1, color: Theme.GLASS_BORDER })
                .borderRadius(14)
                .height(40)
                .layoutWeight(1)
                .onClick((): void => {
                  this.newDraft();
                })
            }
            .width('100%')
            if (this.saveMsg.length > 0) {
              Text(this.saveMsg)
                .fontSize(10)
                .fontColor(this.saveMsg.indexOf('失败') >= 0 ? Theme.ERROR : Theme.TEXT_SECONDARY)
                .width('100%')
            }
            if (this.drafts.length === 0) {
              Text('暂无本地草稿。填写笔录后点「保存草稿」，重启 App 后仍会保留。')
                .fontSize(10)
                .fontColor(Theme.TEXT_TERTIARY)
                .width('100%')
            } else {
              ForEach(this.drafts, (d: FieldDraft) => {
                Column({ space: 4 }) {
                  Row({ space: 6 }) {
                    Text(formatTime(d.updatedAt))
                      .fontSize(11)
                      .fontColor(Theme.TEXT_SECONDARY)
                    if (d.id === this.currentId) {
                      Text('当前')
                        .fontSize(9)
                        .fontColor(Theme.QUANTUM_BLUE)
                        .padding({ left: 5, right: 5, top: 1, bottom: 1 })
                        .backgroundColor(Theme.HALO_BLUE)
                        .borderRadius(6)
                    }
                    Blank()
                    Text(`${d.images.length} 图`)
                      .fontSize(10)
                      .fontColor(Theme.TEXT_TERTIARY)
                  }
                  .width('100%')
                  Text(d.caseNo.length > 0 || d.location.length > 0
                    ? `${d.caseNo.length > 0 ? '案号 ' + d.caseNo : ''}${d.caseNo.length > 0 && d.location.length > 0 ? ' · ' : ''}${d.location.length > 0 ? '位置 ' + d.location : ''}`
                    : '（未填案号/位置）')
                    .fontSize(11)
                    .fontColor(Theme.TEXT_SECONDARY)
                    .width('100%')
                    .maxLines(1)
                    .textOverflow({ overflow: TextOverflow.Ellipsis })
                  Text(this.draftPreview(d))
                    .fontSize(13)
                    .fontColor(Theme.TEXT_PRIMARY)
                    .width('100%')
                    .maxLines(2)
                    .textOverflow({ overflow: TextOverflow.Ellipsis })
                  Row({ space: 8 }) {
                    Button('打开继续编辑')
                      .fontSize(12)
                      .fontColor(Theme.QUANTUM_BLUE)
                      .backgroundColor(Theme.HALO_BLUE)
                      .borderRadius(10)
                      .height(32)
                      .onClick((): void => {
                        this.openDraft(d);
                      })
                    Button('删除')
                      .fontSize(12)
                      .fontColor(Theme.ERROR)
                      .backgroundColor('rgba(239,68,68,0.10)')
                      .borderRadius(10)
                      .height(32)
                      .enabled(!this.saveBusy)
                      .onClick((): void => {
                        void this.deleteDraft(d.id);
                      })
                  }
                  .width('100%')
                }
                .width('100%')
                .padding(10)
                .backgroundColor('#FFFFFF')
                .borderRadius(12)
                .border({ width: 1, color: Theme.GLASS_BORDER })
              }, (d: FieldDraft): string => `${d.id}_${d.updatedAt}`)
            }
          }
          .width('100%')
          .padding(12)
          .backgroundColor(Theme.GLASS_CARD)
          .borderRadius(18)
          .border({ width: 1, color: Theme.GLASS_BORDER })

          // 提交到犀照
          Column({ space: 8 }) {
            Text('提交到犀照')
              .fontSize(13)
              .fontWeight(FontWeight.Medium)
              .fontColor(Theme.TEXT_PRIMARY)
              .width('100%')
            Text('将笔录文本（.txt）与已选图片通过犀照入库接口（/ingest/file，需 X-Sync-Token）真实上传；未配置或失败会如实提示。')
              .fontSize(10)
              .fontColor(Theme.TEXT_TERTIARY)
              .width('100%')
            Button(this.uploadBusy ? '提交中…' : '提交到犀照')
              .fontSize(15)
              .fontWeight(FontWeight.Medium)
              .fontColor('#FFFFFF')
              .backgroundColor(Theme.ACCENT_PURPLE)
              .borderRadius(14)
              .height(44)
              .width('100%')
              .enabled(!this.uploadBusy)
              .onClick((): void => {
                void this.submitToXizhao();
              })
            if (this.uploadStatus.length > 0) {
              Text(this.uploadStatus)
                .fontSize(12)
                .fontWeight(FontWeight.Medium)
                .fontColor(this.uploadStatusColor())
                .width('100%')
            }
            if (this.uploadDetail.length > 0) {
              Column({ space: 3 }) {
                ForEach(this.uploadDetail, (line: string, index: number) => {
                  Text(line)
                    .fontSize(10)
                    .fontColor(line.indexOf('失败') >= 0 || line.indexOf('错误') >= 0 ? Theme.ERROR : Theme.TEXT_SECONDARY)
                    .width('100%')
                }, (line: string, index: number): string => `${index}_${line}`)
              }
              .width('100%')
              .padding(8)
              .backgroundColor('#FFFFFF')
              .borderRadius(10)
              .border({ width: 1, color: Theme.GLASS_BORDER })
            }
          }
          .width('100%')
          .padding(12)
          .backgroundColor(Theme.GLASS_CARD)
          .borderRadius(18)
          .border({ width: 1, color: Theme.GLASS_BORDER })
        }
        .width('100%')
        .padding({ bottom: 18 })
      }
      .layoutWeight(1)
      .width('100%')
      .scrollBar(BarState.Auto)
    }
    .width('100%')
    .height('100%')
    .padding({ left: 14, right: 14, top: 10, bottom: 10 })
    .backgroundColor(Theme.BG_DEEP)
    .expandSafeArea([SafeAreaType.SYSTEM], [SafeAreaEdge.TOP, SafeAreaEdge.BOTTOM])
  }
}
