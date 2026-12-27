// 环境声采集：@kit.AudioKit AudioCapturer 真实录制 30 秒 16kHz 单声道 16-bit PCM → WAV 文件，
// 实时显示电平/时长，录完计算 RMS 底噪与 SHA256；AudioRenderer 真实回放；
// 上传 kind=other，meta.audio:{duration_ms,sample_rate,channels,noise_floor_est,...}，文件扩展名 .wav。
import { common, abilityAccessCtrl, Permissions } from '@kit.AbilityKit';
import { promptAction } from '@kit.ArkUI';
import { audio } from '@kit.AudioKit';
import { Theme } from '../theme/Theme';
import { stepReporter, refs1, refs2 } from '../common/StepReporter';
import {
  CaptureUploadReq,
  CaptureUploadResult,
  UploadResultView,
  buildCaptureMeta,
  describeUploadResult,
  genClientId,
  captureService
} from './CaptureService';
import {
  formatBytes,
  formatDateTime
} from './CapturePure';
import {
  audioLevelPercent,
  computePcmRmsDbfs,
  formatDurationText,
  wrapPcmAsWav
} from './CaptureMultiPure';

const MAX_RECORD_MS: number = 30000;
const SAMPLE_RATE: number = 16000;
const CHANNELS: number = 1;

interface AudioTake {
  path: string;
  name: string;
  size: number;
  sha: string;
  durationMs: number;
  noiseDbfs: number;
  chunks: Uint8Array[];
}

@Component
export struct AudioTool {
  @Prop caseId: string = '';
  @Prop caseLabel: string = '';
  @Prop deviceName: string = '';
  onDone: () => void = (): void => {};
  /** 切换到同组「执法记录仪」工具（保留旧 key 与 capture_type 不变） */
  onSwitchMode: () => void = (): void => {};
  @State private recording: boolean = false;
  @State private elapsedMs: number = 0;
  @State private levelPercent: number = 0;
  @State private dbfs: number = -120;
  @State private notice: string = '';
  @State private error: string = '';
  @State private take: AudioTake | null = null;
  @State private playing: boolean = false;
  @State private uploading: boolean = false;
  @State private title: string = '';
  @State private resultText: string = '';
  @State private resultOk: boolean = false;
  @State private resultWarn: boolean = false;
  private ctxReady: boolean = false;
  private capturer: audio.AudioCapturer | null = null;
  private renderer: audio.AudioRenderer | null = null;
  private playStop: boolean = false;
  private stopRequested: boolean = false;
  private recordChunks: Uint8Array[] = [];
  private recordStartAt: number = 0;
  private timer: number = -1;
  private lastLevelAt: number = 0;

  aboutToDisappear(): void {
    // 页面销毁时若仍在录音：停止定时器并真实释放 AudioCapturer，避免麦克风占用与内存累积
    if (this.recording || this.capturer !== null) {
      void this.abandonRecording();
    } else {
      this.cleanupRecording();
    }
    this.stopPlayback();
  }

  /** 放弃当前录音并释放采集器（不生成 WAV，不上传） */
  private async abandonRecording(): Promise<void> {
    if (this.timer !== -1) {
      clearInterval(this.timer);
      this.timer = -1;
    }
    this.recording = false;
    this.stopRequested = true;
    const cap: audio.AudioCapturer | null = this.capturer;
    this.capturer = null;
    this.recordChunks = [];
    if (cap !== null) {
      try {
        cap.off('readData');
      } catch (e1) { /* ignore */ }
      try {
        await cap.stop();
      } catch (e2) { /* 可能尚未 start */ }
      try {
        await cap.release();
      } catch (e3) { /* ignore */ }
    }
  }

  private async ensureReady(): Promise<boolean> {
    if (this.ctxReady) {
      return true;
    }
    try {
      const ctx: common.UIAbilityContext = getContext(this) as common.UIAbilityContext;
      await captureService.ensureInit(ctx);
      this.ctxReady = true;
      return true;
    } catch (e) {
      this.error = `初始化采集服务失败：${JSON.stringify(e)}`;
      return false;
    }
  }

  private async ensureMicPermission(): Promise<boolean> {
    try {
      const ctx: common.UIAbilityContext = getContext(this) as common.UIAbilityContext;
      const at: abilityAccessCtrl.AtManager = abilityAccessCtrl.createAtManager();
      const perms: Permissions[] = ['ohos.permission.MICROPHONE'];
      const res = await at.requestPermissionsFromUser(ctx, perms);
      if (res.authResults.length > 0 && res.authResults[0] === 0) {
        return true;
      }
      this.error = '未授予麦克风权限，无法采集环境声（请到系统设置开启麦克风权限）';
      return false;
    } catch (e) {
      this.error = `申请麦克风权限失败：${JSON.stringify(e)}`;
      return false;
    }
  }

  private cleanupRecording(): void {
    if (this.timer !== -1) {
      clearInterval(this.timer);
      this.timer = -1;
    }
    this.recording = false;
  }

  private async startRecording(): Promise<void> {
    if (this.recording || this.uploading) {
      return;
    }
    if (!(await this.ensureReady())) {
      return;
    }
    if (!(await this.ensureMicPermission())) {
      return;
    }
    this.error = '';
    this.resultText = '';
    this.take = null;
    this.notice = '正在启动麦克风…';
    try {
      const streamInfo: audio.AudioStreamInfo = {
        samplingRate: audio.AudioSamplingRate.SAMPLE_RATE_16000,
        channels: audio.AudioChannel.CHANNEL_1,
        sampleFormat: audio.AudioSampleFormat.SAMPLE_FORMAT_S16LE,
        encodingType: audio.AudioEncodingType.ENCODING_TYPE_RAW
      };
      const capturerInfo: audio.AudioCapturerInfo = {
        source: audio.SourceType.SOURCE_TYPE_MIC,
        capturerFlags: 0
      };
      const options: audio.AudioCapturerOptions = {
        streamInfo: streamInfo,
        capturerInfo: capturerInfo
      };
      const cap: audio.AudioCapturer = await audio.createAudioCapturer(options);
      this.capturer = cap;
      this.recordChunks = [];
      this.stopRequested = false;
      this.elapsedMs = 0;
      this.levelPercent = 0;
      this.dbfs = -120;
      this.recordStartAt = Date.now();
      this.lastLevelAt = 0;
      cap.on('readData', (data: ArrayBuffer): void => {
        if (this.stopRequested) {
          return;
        }
        if (data === undefined || data.byteLength <= 0) {
          return;
        }
        const copy: Uint8Array = new Uint8Array(data.byteLength);
        copy.set(new Uint8Array(data));
        this.recordChunks.push(copy);
        const now: number = Date.now();
        if (now - this.lastLevelAt >= 150) {
          this.lastLevelAt = now;
          const db: number = computePcmRmsDbfs(copy);
          this.dbfs = db;
          this.levelPercent = audioLevelPercent(db);
        }
      });
      await cap.start();
      this.recording = true;
      stepReporter.step('audio', 'recording_started', this.caseId, this.caseLabel, 'started');
      this.notice = '正在录制环境声（16kHz 单声道，最长 30 秒，自动停止）…';
      this.timer = setInterval((): void => {
        if (!this.recording) {
          return;
        }
        const el: number = Date.now() - this.recordStartAt;
        this.elapsedMs = Math.min(MAX_RECORD_MS, el);
        if (el >= MAX_RECORD_MS) {
          void this.stopRecording();
        }
      }, 200);
    } catch (e) {
      this.error = `启动录音失败：${JSON.stringify(e)}（设备可能不支持 AudioCapturer 16k 单声道或麦克风被占用）`;
      this.notice = '';
      this.recording = false;
      // 启动失败时释放可能已创建的 AudioCapturer，避免麦克风占用
      void this.abandonRecording();
    }
  }

  private async stopRecording(): Promise<void> {
    if (!this.recording || this.stopRequested) {
      return;
    }
    this.stopRequested = true;
    this.recording = false;
    if (this.timer !== -1) {
      clearInterval(this.timer);
      this.timer = -1;
    }
    const durationMs: number = Math.min(MAX_RECORD_MS, Date.now() - this.recordStartAt);
    this.elapsedMs = durationMs;
    const cap: audio.AudioCapturer | null = this.capturer;
    this.capturer = null;
    try {
      if (cap !== null) {
        try {
          await cap.stop();
        } catch (e1) { /* 停止异常继续释放 */ }
        try {
          cap.off('readData');
        } catch (e2) { /* ignore */ }
        try {
          await cap.release();
        } catch (e3) { /* ignore */ }
      }
    } catch (e) {
      this.error = `停止录音异常：${JSON.stringify(e)}`;
    }
    if (this.recordChunks.length === 0) {
      this.error = '未采集到音频数据（麦克风可能被占用或系统限制）';
      this.notice = '';
      return;
    }
    this.notice = '正在生成 WAV 文件并计算 SHA256/底噪…';
    try {
      let total: number = 0;
      for (let i: number = 0; i < this.recordChunks.length; i++) {
        total += this.recordChunks[i].length;
      }
      const pcm: Uint8Array = new Uint8Array(total);
      let off: number = 0;
      for (let i: number = 0; i < this.recordChunks.length; i++) {
        pcm.set(this.recordChunks[i], off);
        off += this.recordChunks[i].length;
      }
      const wav: Uint8Array = wrapPcmAsWav(pcm, SAMPLE_RATE, CHANNELS);
      const now: number = Date.now();
      const name: string = `audio_${now}.wav`;
      const path: string = `${captureService.mediaDir()}/${name}`;
      captureService.writeBytesFile(path, wav);
      const sha: string = await captureService.sha256File(path);
      const size: number = captureService.fileSize(path);
      const noise: number = computePcmRmsDbfs(pcm);
      this.dbfs = noise;
      this.levelPercent = audioLevelPercent(noise);
      this.take = {
        path: path, name: name, size: size, sha: sha,
        durationMs: durationMs, noiseDbfs: noise, chunks: this.recordChunks
      };
      const drec: Record<string, Object> = {};
      drec['durationMs'] = durationMs;
      drec['bytes'] = size;
      stepReporter.step('audio', 'recorded', this.caseId, this.caseLabel, 'ok', drec,
        refs1('captureRef', name));
      if (this.title.trim().length === 0) {
        this.title = `环境声 ${formatDateTime(now)}`;
      }
      this.notice = `已生成 ${name}：${formatBytes(size)} · 时长 ${formatDurationText(durationMs)} · 底噪 RMS ${noise} dBFS`;
      promptAction.showToast({ message: '环境声录制完成' });
    } catch (e) {
      this.error = `生成 WAV 失败：${JSON.stringify(e)}`;
      this.take = null;
    }
  }

  private async playTake(): Promise<void> {
    if (this.take === null || this.playing) {
      return;
    }
    if (this.recording) {
      this.error = '录音中不能回放，请先停止';
      return;
    }
    this.error = '';
    this.playStop = false;
    this.playing = true;
    let renderer: audio.AudioRenderer | null = null;
    try {
      const streamInfo: audio.AudioStreamInfo = {
        samplingRate: audio.AudioSamplingRate.SAMPLE_RATE_16000,
        channels: audio.AudioChannel.CHANNEL_1,
        sampleFormat: audio.AudioSampleFormat.SAMPLE_FORMAT_S16LE,
        encodingType: audio.AudioEncodingType.ENCODING_TYPE_RAW
      };
      const rendererInfo: audio.AudioRendererInfo = {
        usage: audio.StreamUsage.STREAM_USAGE_MEDIA,
        rendererFlags: 0
      };
      const opts: audio.AudioRendererOptions = { streamInfo: streamInfo, rendererInfo: rendererInfo };
      renderer = await audio.createAudioRenderer(opts);
      this.renderer = renderer;
      await renderer.start();
      const chunks: Uint8Array[] = this.take.chunks;
      for (let i: number = 0; i < chunks.length; i++) {
        if (this.playStop) {
          break;
        }
        const c: Uint8Array = chunks[i];
        // 写缓冲需独立 ArrayBuffer 副本
        const ab: ArrayBuffer = new ArrayBuffer(c.length);
        new Uint8Array(ab).set(c);
        await renderer.write(ab);
      }
      try {
        await renderer.drain();
      } catch (de) { /* ignore */ }
      try {
        await renderer.stop();
      } catch (se) { /* ignore */ }
      this.notice = '回放结束';
    } catch (e) {
      this.error = `回放失败：${JSON.stringify(e)}（可仅使用已保存的 WAV 文件）`;
    } finally {
      if (renderer !== null) {
        try {
          await renderer.release();
        } catch (re) { /* ignore */ }
      }
      this.renderer = null;
      this.playing = false;
    }
  }

  private stopPlayback(): void {
    this.playStop = true;
  }

  private async upload(): Promise<void> {
    if (this.uploading || this.recording) {
      return;
    }
    if (!(await this.ensureReady())) {
      return;
    }
    if (this.caseId.trim().length === 0) {
      this.error = '请先在采集中心顶部选择关联案件';
      return;
    }
    if (this.take === null) {
      this.error = '请先录制环境声';
      return;
    }
    const take: AudioTake = this.take;
    this.uploading = true;
    this.error = '';
    this.resultText = '';
    const now: number = Date.now();
    const title: string = this.title.trim().length > 0 ? this.title.trim() : `环境声 ${formatDateTime(now)}`;
    const audioMeta: Record<string, Object> = {
      'duration_ms': take.durationMs,
      'sample_rate': SAMPLE_RATE,
      'channels': CHANNELS,
      'bits_per_sample': 16,
      'format': 'wav',
      'noise_floor_est': take.noiseDbfs,
      'noise_floor_dbfs': take.noiseDbfs,
      'sha256': take.sha,
      'file_size': take.size
    };
    const extra: Record<string, Object> = { 'audio': audioMeta };
    const meta: Record<string, Object> = buildCaptureMeta(
      this.caseId, this.caseLabel, this.deviceName, title, '环境声', now, extra);
    const req: CaptureUploadReq = {
      caseId: this.caseId.trim(),
      kind: 'other',
      title: title,
      localPath: take.path,
      mime: 'audio/wav',
      fileName: take.name,
      meta: meta,
      sha256: take.sha,
      clientId: genClientId()
    };
    this.notice = `正在上传环境声（${formatBytes(take.size)}）…`;
    const dstart: Record<string, Object> = {};
    dstart['durationMs'] = take.durationMs;
    dstart['bytes'] = take.size;
    stepReporter.step('audio', 'upload_started', this.caseId, this.caseLabel, 'started', dstart,
      refs2('taskId', req.clientId, 'captureRef', take.name));
    try {
      const r: CaptureUploadResult = await captureService.uploadCapture(req);
      const okText: string = `上传成功：环境声 ${formatBytes(r.size)} · 时长 ${formatDurationText(take.durationMs)} · 底噪 ${take.noiseDbfs} dBFS${r.code.length > 0 ? ' · 编号 ' + r.code : ''}`;
      const view: UploadResultView = describeUploadResult(r, okText);
      this.resultOk = view.ok;
      this.resultWarn = view.warn;
      this.resultText = view.text;
      const rref: Record<string, string> = {};
      if (r.captureId.length > 0) { rref['captureId'] = r.captureId; } else { rref['taskId'] = req.clientId; }
      if (r.evidenceId.length > 0) { rref['evidenceRef'] = r.evidenceId; }
      const dres: Record<string, Object> = {};
      dres['durationMs'] = take.durationMs;
      dres['status'] = r.status;
      stepReporter.step('audio', 'uploaded', this.caseId, this.caseLabel,
        r.ok ? 'ok' : (r.queued ? 'queued' : 'failed'), dres, rref);
      if (r.ok) {
        this.notice = '环境声已上传（kind=other，.wav）';
        promptAction.showToast({ message: '环境声已上传' });
      } else {
        this.notice = view.notice;
        promptAction.showToast({ message: view.toast });
      }
    } catch (e) {
      this.resultOk = false;
      this.resultWarn = false;
      this.resultText = `上传异常：${JSON.stringify(e)}`;
      this.error = this.resultText;
      stepReporter.step('audio', 'uploaded', this.caseId, this.caseLabel, 'failed',
        undefined, refs1('taskId', req.clientId));
    } finally {
      this.uploading = false;
    }
  }

  build() {
    Column({ space: 10 }) {
      Row({ space: 8 }) {
        Text('环境声采集').fontSize(18).fontWeight(FontWeight.Bold).fontColor(Theme.TEXT_PRIMARY).layoutWeight(1)
        Text('返回采集中心').fontSize(11).fontColor(Theme.QUANTUM_BLUE)
          .accessibilityText('返回采集中心')
          .onClick((): void => { this.onDone(); })
      }.width('100%')
      Text(this.caseId.length > 0 ? `关联案件：${this.caseLabel.length > 0 ? this.caseLabel : this.caseId}` : '未选择案件：请返回采集中心顶部选择案件')
        .fontSize(11).fontColor(this.caseId.length > 0 ? Theme.TEXT_SECONDARY : Theme.WARNING).width('100%')

      Flex({ wrap: FlexWrap.Wrap, alignItems: ItemAlign.Center }) {
        Text('录音与记录：环境声（30s WAV）').fontSize(11).fontColor(Theme.TEXT_SECONDARY)
          .margin({ right: 8, bottom: 4 })
        Text('切换到执法记录仪（分段录像）→').fontSize(11).fontColor(Theme.QUANTUM_BLUE)
          .padding({ left: 8, right: 8, top: 5, bottom: 5 })
          .backgroundColor(Theme.GLASS_STRONG).borderRadius(8)
          .margin({ bottom: 4 })
          .accessibilityText('切换到执法记录仪')
          .onClick((): void => { this.onSwitchMode(); })
      }.width('100%')

      Column({ space: 6 }) {
        Text('环境声：AudioCapturer 真实录制 30 秒，16kHz / 单声道 / 16-bit PCM，保存为 .wav 并计算 RMS 底噪估计。')
          .fontSize(11).fontColor(Theme.TEXT_SECONDARY).width('100%')
        Text(`录制时长：${formatDurationText(this.elapsedMs)} / 00:30 · 实时电平 ${this.levelPercent}%（${this.dbfs} dBFS）`)
          .fontSize(12).fontWeight(FontWeight.Medium).fontColor(Theme.TEXT_PRIMARY).width('100%')
        Progress({ value: this.levelPercent, total: 100, type: ProgressType.Linear }).width('100%')
        Progress({ value: this.elapsedMs, total: MAX_RECORD_MS, type: ProgressType.Linear }).width('100%')
      }
      .width('100%').padding(10).backgroundColor(Theme.GLASS_CARD).borderRadius(12)
      .border({ width: 1, color: Theme.GLASS_BORDER })

      if (!this.recording) {
        Button(this.take === null ? '开始录制（最长 30 秒）' : '重新录制（最长 30 秒）')
          .width('100%').height(48).type(ButtonType.Capsule)
          .backgroundColor(Theme.QUANTUM_BLUE).fontColor('#FFFFFF')
          .enabled(!this.uploading && !this.playing)
          .accessibilityText('开始录制环境声')
          .onClick((): void => { void this.startRecording(); })
      } else {
        Button('停止并保存')
          .width('100%').height(48).type(ButtonType.Capsule)
          .backgroundColor(Theme.ERROR).fontColor('#FFFFFF')
          .accessibilityText('停止并保存环境声')
          .onClick((): void => { void this.stopRecording(); })
      }

      if (this.take !== null) {
        Column({ space: 6 }) {
          Text(`🎧 ${this.take.name}`).fontSize(13).fontWeight(FontWeight.Medium).fontColor(Theme.TEXT_PRIMARY).width('100%')
          Text(`大小 ${formatBytes(this.take.size)} · 时长 ${formatDurationText(this.take.durationMs)} · 底噪 RMS ${this.take.noiseDbfs} dBFS`)
            .fontSize(11).fontColor(Theme.TEXT_SECONDARY).width('100%')
          Text(`SHA256 ${this.take.sha}`).fontSize(9).fontColor(Theme.TEXT_TERTIARY).width('100%')
          Row({ space: 8 }) {
            Button(this.playing ? '回放中…' : '回放').layoutWeight(1).height(48).type(ButtonType.Capsule)
              .backgroundColor(Theme.GLASS_STRONG).fontColor(Theme.TEXT_PRIMARY).fontSize(12)
              .enabled(!this.playing && !this.uploading)
              .accessibilityText('回放环境声')
              .onClick((): void => { void this.playTake(); })
            Button('停止回放').layoutWeight(1).height(48).type(ButtonType.Capsule)
              .backgroundColor(Theme.GLASS_STRONG).fontColor(Theme.TEXT_PRIMARY).fontSize(12)
              .enabled(this.playing)
              .accessibilityText('停止回放')
              .onClick((): void => { this.stopPlayback(); })
          }.width('100%')
          Text('回放使用 AudioRenderer 真实播放内存 PCM；如设备不支持会明确提示，不影响已保存 WAV 上传。')
            .fontSize(9).fontColor(Theme.TEXT_TERTIARY).width('100%')
        }
        .width('100%').padding(10).backgroundColor(Theme.GLASS_CARD).borderRadius(12)
        .border({ width: 1, color: Theme.GLASS_BORDER })

        TextInput({ placeholder: '标题，例如 现场环境声', text: this.title })
          .onChange((v: string): void => { this.title = v; })
        Button(this.uploading ? '上传中…' : '上传环境声（kind=other）')
          .width('100%').height(48).type(ButtonType.Capsule)
          .backgroundColor(Theme.ACCENT_PURPLE).fontColor('#FFFFFF')
          .enabled(!this.uploading && !this.recording)
          .accessibilityText('上传环境声')
          .onClick((): void => { void this.upload(); })
      }

      if (this.notice.length > 0) {
        Text(this.notice).fontSize(11).fontColor(Theme.TEXT_SECONDARY).width('100%')
      }
      if (this.error.length > 0) {
        Text(this.error).fontSize(11).fontColor(Theme.ERROR).width('100%')
      }
      if (this.resultText.length > 0) {
        Text(this.resultText)
          .fontSize(11)
          .fontColor(this.resultOk ? Theme.SUCCESS : (this.resultWarn ? Theme.WARNING : Theme.ERROR))
          .width('100%').padding(8).backgroundColor(Theme.GLASS_CARD).borderRadius(10)
      }
    }
    .width('100%').padding(12)
  }
}
