// 会议视频导入：原生解码音轨 → 重采样 16k 单声道 → 直接喂给流式 ASR（无需扬声器外放）；
// 同时每 5 秒取一帧做 OCR。音轨不可用时才回退为扬声器外放 + 麦克风收音。
import { media } from '@kit.MediaKit';
import { picker } from '@kit.CoreFileKit';
import { fileIo } from '@kit.CoreFileKit';
import { textRecognition } from '@kit.CoreVisionKit';
import { image } from '@kit.ImageKit';
import { common } from '@kit.AbilityKit';
import { promptAction } from '@kit.ArkUI';
import { BusinessError } from '@kit.BasicServicesKit';
import { Theme } from '../theme/Theme';
import { FileUtil } from '../common/FileUtil';
import { PermissionService } from '../common/PermissionService';
import { speechAdapter } from '../speech/SpeechAdapter';
import { micCapturer } from '../speech/MicCapturer';
import { agentBus } from '../agents/AgentBus';
import { meetingContext } from '../agents/MeetingContext';
import { Topics } from '../common/EventBus';
import { probeTracks, extractWav } from 'libmediaextract.so';
import { TextDedup } from '../common/TextDedup';
import { FrameDedup } from '../common/FrameDedup';
import { stepReporter, refs1 } from '../common/StepReporter';

// 直接音轨识别参数：ASR 需 16k 单声道 16bit；每 100ms 送入一段，匹配真实麦克风节奏
const TARGET_SR: number = 16000;
const CHUNK_MS: number = 100;

@Component
export struct VideoImportPanel {
  @State private fileName: string = '';
  @State private filePath: string = '';
  @State private running: boolean = false;
  @State private status: string = '';
  @State private progress: number = 0;
  @State private frameText: string = '';
  onRunningChange: (running: boolean) => void = (_r: boolean): void => {};

  private player: media.AVPlayer | null = null;
  private generator: media.AVImageGenerator | null = null;
  private playFd: number = -1;
  private frameFd: number = -1;
  private timer: number = -1;
  private sampling: boolean = false;
  private ocrReady: boolean = false;
  private finishing: boolean = false;
  private started: boolean = false;
  private recentFrames: string[] = [];
  private recentHashes: string[] = [];
  private audioPath: string = '';
  // 直接音轨识别：把原生解码出的 WAV 以实时节奏喂给豆包流式 ASR，无需扬声器外放。
  private feedFd: number = -1;
  private feedTimer: number = -1;
  private wavSr: number = 16000;
  private wavCh: number = 1;
  private wavDataOffset: number = 44;
  private wavDataBytes: number = 0;
  private feedPos: number = 0;
  /** 是否由本面板启动了外部麦克风采集（只停自己启动的，避免误停会议录音） */
  private ownsMic: boolean = false;

  private onState = (state: media.AVPlayerState): void => {
    if (state === 'initialized') {
      this.player?.prepare().catch((e: BusinessError): void => {
        this.status = `播放器准备失败 ${e.code}`;
      });
    } else if (state === 'prepared') {
      this.player?.play().catch((e: BusinessError): void => {
        this.status = `播放失败 ${e.code}`;
      });
    } else if (state === 'playing') {
      if (!this.started) {
        this.started = true;
        this.beginCapture();
      }
    } else if (state === 'completed') {
      this.finish('视频播放完毕，已生成纪要');
    }
  };

  /** 面板被销毁（收起导入/离开会议页）时清理定时器、播放器、截图器、fd 与麦克风，避免后台泄漏 */
  aboutToDisappear(): void {
    if (this.running) {
      void this.stop();
      return;
    }
    if (!this.finishing) {
      void this.cleanupPartial();
    }
  }

  private async pick(): Promise<void> {
    try {
      const ctx: common.UIAbilityContext = getContext(this) as common.UIAbilityContext;
      const docPicker: picker.DocumentViewPicker = new picker.DocumentViewPicker(ctx);
      const options: picker.DocumentSelectOptions = new picker.DocumentSelectOptions();
      options.maxSelectNumber = 1;
      options.fileSuffixFilters = ['.mp4', '.mov', '.mkv', '.avi', '.webm'];
      const uris: string[] = await docPicker.select(options);
      if (uris.length === 0) {
        return;
      }
      const uri: string = uris[0];
      const dot: number = uri.lastIndexOf('.');
      const ext: string = dot >= 0 ? uri.substring(dot) : '.mp4';
      const dest: string = FileUtil.filesPath(`meeting_video_${Date.now()}${ext}`);
      const src = fileIo.openSync(uri, fileIo.OpenMode.READ_ONLY);
      try {
        const size: number = fileIo.statSync(src.fd).size;
        const out = fileIo.openSync(dest, fileIo.OpenMode.CREATE | fileIo.OpenMode.READ_WRITE);
        try {
          // 注意：readSync/writeSync 的 offset 是“当前 filePointer + offset”（相对），
          // 不能拿绝对偏移反复传；这里用顺序读写，靠 filePointer 自增。
          const buf: ArrayBuffer = new ArrayBuffer(1024 * 1024);
          let done: number = 0;
          while (done < size) {
            const n: number = fileIo.readSync(src.fd, buf);
            if (n <= 0) {
              break;
            }
            fileIo.writeSync(out.fd, buf, { length: n });
            done += n;
          }
        } finally {
          fileIo.closeSync(out);
        }
      } finally {
        fileIo.closeSync(src);
      }
      this.filePath = dest;
      this.fileName = dest.substring(dest.lastIndexOf('/') + 1);
      let tracks: number = -99;
      try { tracks = probeTracks(this.filePath); } catch (e) { tracks = -98; }
      this.status = `已选择视频（native 轨道数 ${tracks}），点“开始导入”`;
      const dv: Record<string, Object> = {};
      dv['file'] = this.fileName;
      stepReporter.step('meeting', 'video_picked', undefined, undefined, 'ok', dv,
        refs1('evidenceRef', this.fileName));
    } catch (e) {
      const err = e as BusinessError;
      this.status = `选择视频失败 ${err.code ?? ''}：${err.message ?? JSON.stringify(e)}`;
      stepReporter.step('meeting', 'video_picked', undefined, undefined, 'failed');
    }
  }

  private async start(): Promise<void> {
    if (this.running || this.filePath.length === 0) {
      return;
    }
    const ctx: common.UIAbilityContext = getContext(this) as common.UIAbilityContext;
    const micOk: boolean = await PermissionService.microphone(ctx);
    if (!micOk) {
      this.status = '麦克风未授权，无法收听视频声音';
      return;
    }
    this.running = true;
    this.started = false;
    this.onRunningChange(true);
    stepReporter.step('meeting', 'video_import_started', undefined, undefined, 'started',
      undefined, refs1('evidenceRef', this.fileName));
    this.progress = 0;
    this.frameText = '';
    this.status = '正在准备播放器…';
    try {
      const stat = fileIo.statSync(this.filePath);
      this.playFd = fileIo.openSync(this.filePath, fileIo.OpenMode.READ_ONLY).fd;
      this.frameFd = fileIo.openSync(this.filePath, fileIo.OpenMode.READ_ONLY).fd;

      this.generator = await media.createAVImageGenerator();
      this.generator.fdSrc = { fd: this.frameFd, offset: 0, length: stat.size };
      await textRecognition.init();
      this.ocrReady = true;

      this.player = await media.createAVPlayer();
      this.player.on('stateChange', this.onState);
      this.player.fdSrc = { fd: this.playFd, offset: 0, length: stat.size };
      // 原生音轨提取：解码为 PCM WAV，随后以实时节奏直接喂给 ASR，无需麦克风/扬声器
      this.stopFeed();
      this.audioPath = '';
      try {
        const wav: string = FileUtil.filesPath(`meeting_audio_${Date.now()}.wav`);
        const bytes: number = extractWav(this.filePath, wav);
        if (bytes > 0 && this.parseWav(wav)) {
          this.audioPath = wav;
          this.feedFd = fileIo.openSync(wav, fileIo.OpenMode.READ_ONLY).fd;
          // 把 filePointer 定位到 data 段起点，之后顺序读取（offset 是相对指针，不能再叠加绝对偏移）
          fileIo.lseek(this.feedFd, this.wavDataOffset, fileIo.WhenceType.SEEK_SET);
          this.feedPos = 0;
          this.status = `已提取音轨 ${Math.round(bytes / 1024)} KB，将直接识别（无需扬声器）`;
        } else {
          this.status = '未提取到可用音轨，将回退为扬声器外放收音';
        }
      } catch (e) {
        this.audioPath = '';
        this.status = `音轨提取失败（${JSON.stringify(e)}），将回退为扬声器外放收音`;
      }
      console.info(`[VideoImport] file=${this.filePath} audio=${this.audioPath} sr=${this.wavSr} ch=${this.wavCh} bytes=${this.wavDataBytes}`);
      // 不等播放器进入 playing：立即开始识别，播放器只用于取帧 OCR。
      // 这样即使视频播放异常，只要音轨提取成功就仍能转写。
      this.started = true;
      await this.beginCapture();
    } catch (e) {
      this.status = `启动失败：${JSON.stringify(e)}`;
      this.running = false;
      this.onRunningChange(false);
      stepReporter.step('meeting', 'video_import_started', undefined, undefined, 'failed',
        undefined, refs1('evidenceRef', this.fileName));
      await this.cleanupPartial();
    }
  }

  /** 启动失败/异常时的部分资源回收，避免播放器、截图器与 fd 泄漏 */
  private async cleanupPartial(): Promise<void> {
    if (this.timer >= 0) {
      clearInterval(this.timer);
      this.timer = -1;
    }
    this.stopFeed();
    if (this.ownsMic) {
      this.ownsMic = false;
      try { await micCapturer.stop(); } catch (e) { console.error(`[VideoImport] partial mic: ${JSON.stringify(e)}`); }
    }
    try {
      if (this.player !== null) {
        this.player.off('stateChange', this.onState);
        await this.player.release();
      }
    } catch (e) {
      console.error(`[VideoImport] partial player: ${JSON.stringify(e)}`);
    }
    try {
      if (this.generator !== null) {
        await this.generator.release();
      }
    } catch (e) {
      console.error(`[VideoImport] partial generator: ${JSON.stringify(e)}`);
    }
    if (this.ocrReady) {
      try { await textRecognition.release(); } catch (e) { console.error(`${JSON.stringify(e)}`); }
      this.ocrReady = false;
    }
    if (this.playFd >= 0) { try { fileIo.closeSync(this.playFd); } catch (e) {} this.playFd = -1; }
    if (this.frameFd >= 0) { try { fileIo.closeSync(this.frameFd); } catch (e) {} this.frameFd = -1; }
    this.player = null;
    this.generator = null;
  }

  private async beginCapture(): Promise<void> {
    if (this.running === false) {
      return;
    }
    await agentBus.dispatch(agentBus.createMessage('ui', 'orchestrator', Topics.MEETING_START, {
      title: this.fileName, domain: 'general'
    }));
    // 优先走"直接音轨识别"：把提取出的 PCM 帧喂给识别引擎（云端或端侧均可），不需要扬声器外放。
    const canFeed: boolean = this.audioPath.length > 0 && this.feedFd >= 0;
    console.info(`[VideoImport] backend=${speechAdapter.currentBackend()} canFeed=${canFeed} bytes=${this.wavDataBytes}`);
    // 只有走直接音轨时才静音；回退麦克风时必须外放，否则麦克风听不到任何声音
    try { this.player?.setVolume(canFeed ? 0 : 1); } catch (e) { console.warn(`[VideoImport] volume: ${JSON.stringify(e)}`); }
    if (canFeed) {
      this.feedPos = 0;
      this.status = '已提取音轨，正在直接识别（无需扬声器）';
      this.feedTimer = setInterval((): void => { this.feedTick(); }, CHUNK_MS);
    } else if (speechAdapter.needsExternalMic()) {
      await micCapturer.start((buf: ArrayBuffer): void => {
        const frame = agentBus.createMessage('ui', 'perception', Topics.AUDIO_FRAME, { pcm: buf });
        agentBus.dispatch(frame).catch((e: Object): void => {
          const msg: string = e instanceof Error ? e.message : JSON.stringify(e);
          if (msg.indexOf('AGENT_UNAVAILABLE') < 0) {
            console.error(`[VideoImport] audio frame dispatch: ${msg}`);
          }
        });
      });
      this.ownsMic = true;
      this.status = '麦克风收音中：请保持扬声器出声';
    } else {
      // 端侧识别引擎自带麦克风采集；此时只能靠外放收音
      this.status = '未提取到音轨：将使用麦克风收音（端侧识别），请保持扬声器出声';
    }
    this.timer = setInterval((): void => { this.tick(); }, 5000);
    this.tick();
  }

  /** 解析原生写出的 PCM WAV 头（16bit，可能为 48k 立体声），确定采样率/声道/data 区间 */
  private parseWav(path: string): boolean {
    const f = fileIo.openSync(path, fileIo.OpenMode.READ_ONLY);
    try {
      const size: number = fileIo.statSync(f.fd).size;
      if (size < 44) {
        return false;
      }
      const hb: ArrayBuffer = new ArrayBuffer(44);
      fileIo.readSync(f.fd, hb, { offset: 0 });
      const h: Uint8Array = new Uint8Array(hb);
      if (h[36] !== 0x64 || h[37] !== 0x61 || h[38] !== 0x74 || h[39] !== 0x61) {
        return false;
      }
      const ch: number = h[22] | (h[23] << 8);
      const sr: number = ((h[24] | (h[25] << 8) | (h[26] << 16) | (h[27] << 24)) >>> 0);
      const bits: number = h[34] | (h[35] << 8);
      const dataBytes: number = ((h[40] | (h[41] << 8) | (h[42] << 16) | (h[43] << 24)) >>> 0);
      if (ch < 1 || ch > 2 || sr < 8000 || sr > 96000 || bits !== 16) {
        return false;
      }
      this.wavCh = ch;
      this.wavSr = sr;
      this.wavDataOffset = 44;
      this.wavDataBytes = Math.min(dataBytes, size - 44);
      return this.wavDataBytes > 0;
    } finally {
      fileIo.closeSync(f);
    }
  }

  /** 每 100ms 读取一段音轨、转单声道/重采样到 16k，喂给流式 ASR（与真实麦克风节奏一致） */
  private feedTick(): void {
    if (!this.running || this.feedFd < 0) {
      this.stopFeed();
      return;
    }
    const remain: number = this.wavDataBytes - this.feedPos;
    if (remain <= 0) {
      this.stopFeed();
      this.status = '音轨已全部送入识别，等待落句';
      return;
    }
    const unit: number = this.wavCh * 2;
    const want: number = Math.floor(this.wavSr * unit * (CHUNK_MS / 1000));
    const aligned: number = Math.floor(Math.min(want, remain) / unit) * unit;
    if (aligned <= 0) {
      this.stopFeed();
      return;
    }
    const buf: ArrayBuffer = new ArrayBuffer(aligned);
    // 顺序读（fd 已定位到 data 起点），offset 不要再传绝对偏移
    const read: number = fileIo.readSync(this.feedFd, buf, { length: aligned });
    if (read <= 0) {
      this.stopFeed();
      return;
    }
    this.feedPos += read;
    const src: Int16Array = new Int16Array(buf, 0, Math.floor(read / 2));
    const mono: Int16Array = this.toMono(src);
    const res: Int16Array = this.resample(mono, this.wavSr, TARGET_SR);
    if (res.length > 0) {
      speechAdapter.writeAudio(res.buffer as ArrayBuffer);
    }
  }

  private toMono(src: Int16Array): Int16Array {
    if (this.wavCh === 1) {
      return src;
    }
    const frames: number = Math.floor(src.length / this.wavCh);
    const out: Int16Array = new Int16Array(frames);
    for (let i: number = 0; i < frames; i++) {
      let s: number = 0;
      for (let c: number = 0; c < this.wavCh; c++) {
        s += src[i * this.wavCh + c];
      }
      out[i] = Math.round(s / this.wavCh);
    }
    return out;
  }

  /** 线性插值重采样（多声道已转单声道）到 16k，满足豆包 PCM 要求 */
  private resample(src: Int16Array, from: number, to: number): Int16Array {
    if (from === to || src.length === 0) {
      return src;
    }
    const outLen: number = Math.max(1, Math.floor(src.length * to / from));
    const out: Int16Array = new Int16Array(outLen);
    const ratio: number = from / to;
    for (let i: number = 0; i < outLen; i++) {
      const pos: number = i * ratio;
      const i0: number = Math.floor(pos);
      const i1: number = i0 + 1 < src.length ? i0 + 1 : src.length - 1;
      const frac: number = pos - i0;
      out[i] = Math.round(src[i0] * (1 - frac) + src[i1] * frac);
    }
    return out;
  }

  private stopFeed(): void {
    if (this.feedTimer >= 0) {
      clearInterval(this.feedTimer);
      this.feedTimer = -1;
    }
    if (this.feedFd >= 0) {
      try { fileIo.closeSync(this.feedFd); } catch (e) { console.warn(`${JSON.stringify(e)}`); }
      this.feedFd = -1;
    }
  }

  /** 把视频关键帧存为 JPEG 并纳入会议配图，导出报告时附图 */
  private async saveFrame(pm: image.PixelMap, caption: string): Promise<void> {
    const packer: image.ImagePacker = image.createImagePacker();
    try {
      const ab: ArrayBuffer = await packer.packing(pm, { format: 'image/jpeg', quality: 70 } as image.PackingOption);
      const path: string = FileUtil.filesPath(`video_frame_${Date.now()}.jpg`);
      FileUtil.writeBytes(path, ab);
      meetingContext.addImage(path, caption);
    } catch (e) {
      console.error(`[VideoImport] saveFrame: ${JSON.stringify(e)}`);
    } finally {
      try { await packer.release(); } catch (e) { console.error(`[VideoImport] packer release: ${JSON.stringify(e)}`); }
    }
  }

  private async tick(): Promise<void> {
    if (!this.running || this.player === null || this.generator === null || this.sampling) {
      return;
    }
    this.sampling = true;
    try {
      const t: number = this.player.currentTime;
      const total: number = this.player.duration;
      if (total > 0) {
        this.progress = Math.min(99, Math.round(t / total * 100));
      }
      if (t > 0 && this.ocrReady) {
        // 画面去重：先取 32×32 小帧计算平均哈希，相似画面跳过 OCR
        const tiny: image.PixelMap = await this.generator.fetchFrameByTime(
          t * 1000, media.AVImageQueryOptions.AV_IMAGE_QUERY_CLOSEST_SYNC,
          { width: 32, height: 32 });
        let hash: string = '';
        try {
          hash = await FrameDedup.aHash(tiny);
        } finally {
          try { tiny.release(); } catch (e) { console.error(`[VideoImport] tiny release: ${JSON.stringify(e)}`); }
        }
        if (FrameDedup.isDuplicate(hash, this.recentHashes)) {
          return;
        }
        this.recentHashes.push(hash);
        if (this.recentHashes.length > 12) {
          this.recentHashes.shift();
        }
        const pm: image.PixelMap = await this.generator.fetchFrameByTime(
          t * 1000, media.AVImageQueryOptions.AV_IMAGE_QUERY_CLOSEST_SYNC,
          { width: 1280, height: 720 });
        try {
          const r: textRecognition.TextRecognitionResult =
            await textRecognition.recognizeText({ pixelMap: pm });
          const text: string = r.value.trim();
          if (text.length >= 4 && !TextDedup.isDuplicate(text, this.recentFrames)) {
            this.recentFrames.push(text);
            if (this.recentFrames.length > 6) {
              this.recentFrames.shift();
            }
            await this.saveFrame(pm, `视频画面：${text.length > 20 ? text.substring(0, 20) : text}`);
            this.frameText = text.length > 120 ? text.substring(0, 120) + '…' : text;
            agentBus.dispatch(agentBus.createMessage('ui', 'vision', Topics.SCREEN_TEXT, {
              chunkId: `video_${Date.now()}`, text: `[视频画面] ${text}`
            })).catch((e: Object): void => {
              console.error(`[VideoImport] vision dispatch: ${JSON.stringify(e)}`);
            });
          }
        } finally {
          try { pm.release(); } catch (e) { console.error(`[VideoImport] pm release: ${JSON.stringify(e)}`); }
        }
      }
    } catch (e) {
      console.error(`[VideoImport] frame: ${JSON.stringify(e)}`);
    } finally {
      this.sampling = false;
    }
  }

  private async stop(): Promise<void> {
    if (!this.running) {
      return;
    }
    await this.finish('已停止导入');
  }

  private async finish(msg: string): Promise<void> {
    if (this.finishing) {
      return;
    }
    this.finishing = true;
    try {
      this.running = false;
      this.onRunningChange(false);
      this.status = '播放结束，正在生成总结、文档与视频…';
      if (this.timer >= 0) {
        clearInterval(this.timer);
        this.timer = -1;
      }
      this.stopFeed();
      try {
        if (this.player !== null) {
          this.player.off('stateChange', this.onState);
          await this.player.stop();
          await this.player.release();
        }
      } catch (e) {
        console.error(`[VideoImport] player: ${JSON.stringify(e)}`);
      }
      try {
        if (this.generator !== null) {
          await this.generator.release();
        }
      } catch (e) {
        console.error(`[VideoImport] generator: ${JSON.stringify(e)}`);
      }
      if (this.ocrReady) {
        try { await textRecognition.release(); } catch (e) { console.error(`${JSON.stringify(e)}`); }
        this.ocrReady = false;
      }
      if (this.playFd >= 0) { fileIo.closeSync(this.playFd); this.playFd = -1; }
      if (this.frameFd >= 0) { fileIo.closeSync(this.frameFd); this.frameFd = -1; }
      this.player = null;
      this.generator = null;
      if (this.ownsMic) {
        this.ownsMic = false;
        try { await micCapturer.stop(); } catch (e) { console.error(`${JSON.stringify(e)}`); }
      }
      try { await speechAdapter.stop(); } catch (e) { console.error(`${JSON.stringify(e)}`); }
      await agentBus.dispatch(agentBus.createMessage('ui', 'orchestrator', Topics.MEETING_STOP, {}));
      await agentBus.dispatch(agentBus.createMessage('ui', 'orchestrator', Topics.MINUTES_FINALIZE, {}));
      this.progress = 100;
      this.status = msg;
      promptAction.showToast({ message: msg });
      stepReporter.step('meeting', 'video_import_finished', undefined, undefined, 'finished',
        undefined, refs1('evidenceRef', this.fileName));
    } catch (e) {
      console.error(`[VideoImport] finish: ${JSON.stringify(e)}`);
      this.running = false;
      this.onRunningChange(false);
      this.status = `结束处理异常：${JSON.stringify(e)}`;
      stepReporter.step('meeting', 'video_import_finished', undefined, undefined, 'failed',
        undefined, refs1('evidenceRef', this.fileName));
    } finally {
      this.finishing = false;
    }
  }

  build() {
    Column({ space: 8 }) {
      Row() {
        Text('导入会议视频')
          .fontSize(13)
          .fontWeight(FontWeight.Medium)
          .fontColor(Theme.TEXT_PRIMARY)
        Blank()
        if (this.running) {
          Text('停止并生成')
            .fontSize(10)
            .fontColor(Theme.ERROR)
            .onClick((): void => { this.stop(); })
        }
      }
      .width('100%')

      Text('选择视频后，应用会直接解析音轨做语音识别（无需扬声器外放），同时每 5 秒截一帧识别画面文字。')
        .fontSize(10)
        .fontColor(Theme.TEXT_SECONDARY)
        .lineHeight(15)

      Row({ space: 8 }) {
        Button(this.fileName.length > 0 ? '重新选择' : '选择视频')
          .type(ButtonType.Capsule)
          .fontSize(11)
          .fontColor(Theme.QUANTUM_BLUE)
          .backgroundColor(Theme.GLASS_STRONG)
          .border({ width: 1, color: Theme.GLASS_BORDER })
          .onClick((): void => { this.pick(); })
        Button(this.running ? '停止' : '开始导入')
          .type(ButtonType.Capsule)
          .fontSize(11)
          .fontColor('#FFFFFF')
          .backgroundColor(this.running ? Theme.ERROR : Theme.QUANTUM_BLUE)
          .enabled(this.filePath.length > 0)
          .onClick((): void => {
            if (this.running) { this.stop(); } else { this.start(); }
          })
        Blank()
      }
      .width('100%')

      if (this.fileName.length > 0) {
        Text(this.fileName)
          .fontSize(10)
          .fontColor(Theme.TEXT_TERTIARY)
          .maxLines(1)
          .textOverflow({ overflow: TextOverflow.Ellipsis })
          .width('100%')
      }

      if (this.running || this.progress > 0) {
        Progress({ value: this.progress, total: 100, type: ProgressType.Linear })
          .width('100%')
          .color(Theme.QUANTUM_BLUE)
      }

      if (this.status.length > 0) {
        Text(this.status)
          .fontSize(10)
          .fontColor(Theme.TEXT_SECONDARY)
          .width('100%')
      }

      if (this.frameText.length > 0) {
        Text(`画面：${this.frameText}`)
          .fontSize(10)
          .fontColor(Theme.TEXT_TERTIARY)
          .maxLines(2)
          .textOverflow({ overflow: TextOverflow.Ellipsis })
          .width('100%')
      }
    }
    .padding(12)
    .width('100%')
    .backgroundColor(Theme.GLASS_CARD)
    .borderRadius(16)
    .border({ width: 1, color: Theme.GLASS_BORDER })
  }
}
