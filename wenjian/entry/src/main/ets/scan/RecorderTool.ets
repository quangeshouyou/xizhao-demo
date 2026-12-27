// 执法记录仪模式：CameraKit 相机输入 + MediaKit AVRecorder 真实录像，每 60 秒自动分段：
// 停止当前段（生成 mp4）→ 计算 SHA256/大小/时长 → 立即开始下一段；显示已录时长/段数/存储剩余/电量。
// “结束记录”后逐段上传 kind=video，meta.duty_recorder:{session_id,segment_index,segment_total,duration_ms,sha256}。
// 权限：CAMERA + MICROPHONE；若设备/硬件限制导致 AVRecorder 接入失败会明确提示可改用“视频采集”（系统录像）。
import { common, abilityAccessCtrl, Permissions } from '@kit.AbilityKit';
import { promptAction } from '@kit.ArkUI';
import { media } from '@kit.MediaKit';
import { camera } from '@kit.CameraKit';
import { fileIo, statfs } from '@kit.CoreFileKit';
import { batteryInfo } from '@kit.BasicServicesKit';
import { captureSettings } from '../common/CaptureSettings';
import { Theme } from '../theme/Theme';
import { stepReporter, refs1 } from '../common/StepReporter';
import {
  CaptureUploadReq,
  CaptureUploadResult,
  GpsInfo,
  captureService
} from './CaptureService';
import {
  buildWatermarkText,
  formatBytes,
  formatDateTime
} from './CapturePure';
import {
  RECORDER_SEGMENT_MS_DEFAULT,
  buildDutyRecorderMeta,
  formatDurationText,
  newRecorderSessionId,
  nextRecorderPhase,
  recorderSegmentFileName
} from './CaptureMultiPure';

interface RecSegment {
  index: number;
  name: string;
  path: string;
  size: number;
  sha: string;
  durationMs: number;
  uploaded: boolean;
  queued: boolean;
  statusText: string;
}

const SEGMENT_MS: number = RECORDER_SEGMENT_MS_DEFAULT;
const MIN_FREE_BYTES: number = 200 * 1024 * 1024;

@Component
export struct RecorderTool {
  @Prop caseId: string = '';
  @Prop caseLabel: string = '';
  @Prop deviceName: string = '';
  onDone: () => void = (): void => {};
  /** 切换到同组「环境声」工具（保留旧 key 与 kind/capture_type 不变） */
  onSwitchMode: () => void = (): void => {};
  @State private phase: string = 'idle';
  @State private sessionId: string = '';
  @State private elapsedMs: number = 0;
  @State private segElapsedMs: number = 0;
  @State private segIndex: number = 0;
  @State private segments: RecSegment[] = [];
  @State private freeText: string = '';
  @State private batteryText: string = '';
  @State private notice: string = '';
  @State private error: string = '';
  @State private uploading: boolean = false;
  @State private progressText: string = '';
  @State private resultText: string = '';
  @State private resultOk: boolean = false;
  @State private resultWarn: boolean = false;
  @State private pendingClear: boolean = false;
  private ctxReady: boolean = false;
  // 当前分段资源
  private recorder: media.AVRecorder | null = null;
  private camInput: camera.CameraInput | null = null;
  private camSession: camera.CaptureSession | null = null;
  private videoOut: camera.VideoOutput | null = null;
  private fileFd: number = -1;
  private segStartAt: number = 0;
  private totalBeforeMs: number = 0;
  private tickTimer: number = -1;
  private rotating: boolean = false;
  private recordingWanted: boolean = false;
  private disposed: boolean = false;

  aboutToDisappear(): void {
    this.disposed = true;
    this.stopTick();
    // 页面销毁时尽量停止录制并释放资源（不上传）
    if (this.phase === 'recording' || this.phase === 'starting') {
      this.recordingWanted = false;
      void this.releaseCurrentSegment(true);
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

  private async ensurePermissions(): Promise<boolean> {
    try {
      const ctx: common.UIAbilityContext = getContext(this) as common.UIAbilityContext;
      const at: abilityAccessCtrl.AtManager = abilityAccessCtrl.createAtManager();
      const perms: Permissions[] = ['ohos.permission.CAMERA', 'ohos.permission.MICROPHONE'];
      const res = await at.requestPermissionsFromUser(ctx, perms);
      const camOk: boolean = res.authResults.length > 0 && res.authResults[0] === 0;
      const micOk: boolean = res.authResults.length > 1 && res.authResults[1] === 0;
      if (!camOk || !micOk) {
        this.error = `权限不足：${!camOk ? '相机 ' : ''}${!micOk ? '麦克风 ' : ''}未授权，执法记录仪无法录像（请到系统设置开启后重试）`;
        return false;
      }
      return true;
    } catch (e) {
      this.error = `申请相机/麦克风权限失败：${JSON.stringify(e)}`;
      return false;
    }
  }

  private updateDeviceStats(): void {
    try {
      const ctx: common.UIAbilityContext = getContext(this) as common.UIAbilityContext;
      const free: number = statfs.getFreeSizeSync(ctx.filesDir);
      this.freeText = formatBytes(free);
    } catch (e) {
      this.freeText = '未知（statfs 不可用）';
    }
    try {
      const soc: number = batteryInfo.batterySOC;
      const charging: boolean = batteryInfo.chargingStatus === batteryInfo.BatteryChargeState.ENABLE;
      this.batteryText = `${soc}%${charging ? '（充电中）' : ''}`;
    } catch (e) {
      this.batteryText = '未知';
    }
  }

  private pickVideoProfile(cap: camera.CameraOutputCapability): camera.VideoProfile | null {
    const list: camera.VideoProfile[] = cap.videoProfiles;
    if (list === undefined || list.length === 0) {
      return null;
    }
    let best: camera.VideoProfile = list[0];
    let bestScore: number = 999999999;
    for (let i: number = 0; i < list.length; i++) {
      const vp: camera.VideoProfile = list[i];
      const w: number = vp.size.width;
      const h: number = vp.size.height;
      // 优先接近 1280x720，且不选过小分辨率
      const score: number = Math.abs(w - 1280) + Math.abs(h - 720) + (w < 640 ? 100000 : 0);
      if (score < bestScore) {
        bestScore = score;
        best = vp;
      }
    }
    return best;
  }

  private stopTick(): void {
    if (this.tickTimer !== -1) {
      clearInterval(this.tickTimer);
      this.tickTimer = -1;
    }
  }

  private startTick(): void {
    this.stopTick();
    this.tickTimer = setInterval((): void => {
      if (this.phase !== 'recording' || this.disposed) {
        return;
      }
      const now: number = Date.now();
      this.elapsedMs = this.totalBeforeMs + (now - this.segStartAt);
      this.segElapsedMs = now - this.segStartAt;
      if (now - this.segStartAt >= SEGMENT_MS && !this.rotating && this.recordingWanted) {
        void this.rotateSegment();
      }
    }, 250);
  }

  private async startSegment(index: number): Promise<boolean> {
    if (!(await this.ensureReady())) {
      return false;
    }
    const ctx: common.UIAbilityContext = getContext(this) as common.UIAbilityContext;
    try {
      // 存储空间保护
      try {
        const free: number = statfs.getFreeSizeSync(ctx.filesDir);
        if (free < MIN_FREE_BYTES) {
          this.error = `存储空间不足（剩余 ${formatBytes(free)} < 200MB），已停止分段录制`;
          return false;
        }
      } catch (se) { /* statfs 不可用时不阻塞 */ }
      const cameraManager: camera.CameraManager = camera.getCameraManager(ctx);
      const devices: camera.CameraDevice[] = cameraManager.getSupportedCameras();
      if (devices === undefined || devices.length === 0) {
        this.error = '未检测到相机设备，无法启动执法记录仪（请改用“视频采集”系统录像）';
        return false;
      }
      let device: camera.CameraDevice = devices[0];
      for (let i: number = 0; i < devices.length; i++) {
        if (devices[i].cameraPosition === camera.CameraPosition.CAMERA_POSITION_BACK) {
          device = devices[i];
          break;
        }
      }
      const capability: camera.CameraOutputCapability = cameraManager.getSupportedOutputCapability(device);
      const vp: camera.VideoProfile | null = this.pickVideoProfile(capability);
      if (vp === null) {
        this.error = '相机不支持视频输出配置，无法录像（请改用“视频采集”系统录像）';
        return false;
      }
      const lowMode: boolean = captureSettings.isLowMode();
      const name: string = recorderSegmentFileName(this.sessionId, index);
      const path: string = `${captureService.mediaDir()}/${name}`;
      const f: fileIo.File = fileIo.openSync(path,
        fileIo.OpenMode.READ_WRITE | fileIo.OpenMode.CREATE | fileIo.OpenMode.TRUNC);
      this.fileFd = f.fd;
      const rec: media.AVRecorder = await media.createAVRecorder();
      this.recorder = rec;
      const fpsMax: number = vp.frameRateRange !== undefined && vp.frameRateRange.max > 0
        ? Math.min(30, vp.frameRateRange.max) : 30;
      const profile: media.AVRecorderProfile = {
        fileFormat: media.ContainerFormatType.CFT_MPEG_4,
        videoCodec: media.CodecMimeType.VIDEO_AVC,
        videoBitrate: lowMode ? 1500000 : 3000000,
        videoFrameWidth: vp.size.width,
        videoFrameHeight: vp.size.height,
        videoFrameRate: fpsMax,
        audioCodec: media.CodecMimeType.AUDIO_AAC,
        audioBitrate: 96000,
        audioChannels: 1,
        audioSampleRate: 48000
      };
      const config: media.AVRecorderConfig = {
        audioSourceType: media.AudioSourceType.AUDIO_SOURCE_TYPE_CAMCORDER,
        videoSourceType: media.VideoSourceType.VIDEO_SOURCE_TYPE_SURFACE_YUV,
        profile: profile,
        url: `fd://${f.fd}`,
        rotation: 0
      };
      await rec.prepare(config);
      const surfaceId: string = await rec.getInputSurface();
      const input: camera.CameraInput = cameraManager.createCameraInput(device);
      this.camInput = input;
      await input.open();
      const session: camera.CaptureSession = cameraManager.createCaptureSession();
      this.camSession = session;
      session.beginConfig();
      session.addInput(input);
      const vout: camera.VideoOutput = cameraManager.createVideoOutput(vp, surfaceId);
      this.videoOut = vout;
      session.addOutput(vout);
      await session.commitConfig();
      await vout.start();
      await session.start();
      await rec.start();
      this.segStartAt = Date.now();
      this.segElapsedMs = 0;
      this.segIndex = index;
      this.phase = 'recording';
      this.rotating = false;
      return true;
    } catch (e) {
      this.error = `启动录像失败：${JSON.stringify(e)}（设备相机/编码器可能被占用或 API 受限；可改用“视频采集”系统录像）`;
      await this.releaseCurrentSegment(true);
      return false;
    }
  }

  private async releaseCurrentSegment(silentStop: boolean): Promise<void> {
    const rec: media.AVRecorder | null = this.recorder;
    const vout: camera.VideoOutput | null = this.videoOut;
    const session: camera.CaptureSession | null = this.camSession;
    const input: camera.CameraInput | null = this.camInput;
    const fd: number = this.fileFd;
    this.recorder = null;
    this.videoOut = null;
    this.camSession = null;
    this.camInput = null;
    this.fileFd = -1;
    if (rec !== null) {
      try {
        await rec.stop();
      } catch (e1) { /* 可能尚未 start */ }
      try {
        await rec.reset();
      } catch (e2) { /* ignore */ }
      try {
        await rec.release();
      } catch (e3) { /* ignore */ }
    }
    if (vout !== null) {
      try {
        await vout.stop();
      } catch (e4) { /* ignore */ }
      try {
        await vout.release();
      } catch (e5) { /* ignore */ }
    }
    if (session !== null) {
      try {
        await session.stop();
      } catch (e6) { /* ignore */ }
      try {
        await session.release();
      } catch (e7) { /* ignore */ }
    }
    if (input !== null) {
      try {
        await input.close();
      } catch (e8) { /* ignore */ }
    }
    if (fd >= 0) {
      try {
        fileIo.closeSync(fd);
      } catch (e9) { /* ignore */ }
    }
    if (silentStop) {
      this.rotating = false;
    }
  }

  private async finalizeActiveSegment(): Promise<RecSegment | null> {
    const index: number = this.segIndex;
    const started: number = this.segStartAt;
    const name: string = recorderSegmentFileName(this.sessionId, index);
    const path: string = `${captureService.mediaDir()}/${name}`;
    const durMs: number = started > 0 ? Math.max(0, Date.now() - started) : 0;
    await this.releaseCurrentSegment(false);
    if (index <= 0) {
      return null;
    }
    let size: number = 0;
    try {
      size = captureService.fileSize(path);
    } catch (e) {
      size = 0;
    }
    if (size <= 0) {
      // 无数据段（启动失败或极短），不纳入分段列表
      return null;
    }
    let sha: string = '';
    try {
      sha = await captureService.sha256File(path);
    } catch (e) {
      sha = '';
    }
    this.totalBeforeMs = this.totalBeforeMs + durMs;
    this.elapsedMs = this.totalBeforeMs;
    const seg: RecSegment = {
      index: index, name: name, path: path, size: size, sha: sha, durationMs: durMs,
      uploaded: false, queued: false, statusText: '未上传'
    };
    this.segments = this.segments.concat([seg]);
    return seg;
  }

  private async rotateSegment(): Promise<void> {
    if (this.rotating || this.phase !== 'recording' || !this.recordingWanted) {
      return;
    }
    this.rotating = true;
    const prevIndex: number = this.segIndex;
    try {
      this.notice = `第 ${prevIndex} 段达到 60 秒，正在停止并开始第 ${prevIndex + 1} 段…`;
      await this.finalizeActiveSegment();
      if (!this.recordingWanted || this.disposed) {
        this.phase = nextRecorderPhase(this.phase, 'stop');
        this.phase = nextRecorderPhase(this.phase, 'stopped');
        this.notice = '分段录制已结束';
        this.stopTick();
        this.rotating = false;
        return;
      }
      const ok: boolean = await this.startSegment(prevIndex + 1);
      if (!ok) {
        this.recordingWanted = false;
        this.phase = 'error';
        this.stopTick();
        this.notice = `自动分段失败，已停止录制；已完成 ${this.segments.length} 段`;
      } else {
        this.notice = `已自动分段：第 ${prevIndex} 段完成，正在录制第 ${prevIndex + 1} 段（每段 60 秒）`;
      }
    } catch (e) {
      this.error = `自动分段异常：${JSON.stringify(e)}`;
      this.recordingWanted = false;
      this.phase = 'error';
      this.stopTick();
      await this.releaseCurrentSegment(true);
    } finally {
      this.rotating = false;
    }
  }

  private async startRecording(): Promise<void> {
    if (this.phase === 'recording' || this.phase === 'starting' || this.uploading) {
      return;
    }
    if (!(await this.ensureReady())) {
      return;
    }
    if (!(await this.ensurePermissions())) {
      return;
    }
    this.error = '';
    this.resultText = '';
    this.pendingClear = false;
    this.segments = [];
    this.elapsedMs = 0;
    this.segElapsedMs = 0;
    this.segIndex = 0;
    this.totalBeforeMs = 0;
    this.sessionId = newRecorderSessionId(Date.now(), Math.floor(Math.random() * 100000));
    this.phase = 'starting';
    this.recordingWanted = true;
    this.rotating = false;
    this.updateDeviceStats();
    this.notice = '正在启动相机与 AVRecorder（约 1-2 秒）…';
    const ok: boolean = await this.startSegment(1);
    if (!ok) {
      if (!this.recordingWanted || this.disposed) {
        // 启动期间用户已结束或离开
        this.phase = 'done';
        this.notice = '分段录制已结束';
        return;
      }
      this.recordingWanted = false;
      this.phase = nextRecorderPhase(this.phase, 'error');
      this.notice = '';
      return;
    }
    if (!this.recordingWanted || this.disposed) {
      // 启动过程中用户点了结束/页面离开：startSegment 已把 phase 置为 recording，这里收尾当前段
      this.recordingWanted = false;
      this.phase = 'stopping';
      this.stopTick();
      await this.finalizeActiveSegment();
      this.phase = 'done';
      this.notice = '分段录制已结束';
      this.updateDeviceStats();
      return;
    }
    this.phase = 'recording';
    this.sessionId = this.sessionId;
    this.notice = `执法记录仪录制中：会话 ${this.sessionId}，每段 60 秒自动分段`;
    this.startTick();
    this.updateDeviceStats();
    promptAction.showToast({ message: '执法记录仪开始录制' });
    stepReporter.step('recorder', 'started', this.caseId, this.caseLabel, 'ok', undefined,
      refs1('taskId', this.sessionId));
  }

  private async stopRecording(): Promise<void> {
    if (this.phase !== 'recording' && this.phase !== 'starting') {
      return;
    }
    this.recordingWanted = false;
    this.stopTick();
    if (this.phase === 'starting') {
      // startSegment 仍在执行：标记 stopping，由 startRecording 在其完成后收尾当前段
      this.phase = 'stopping';
      this.notice = '正在停止录制…';
      return;
    }
    this.phase = nextRecorderPhase(this.phase, 'stop');
    this.notice = '正在停止当前段并生成文件…';
    if (this.rotating) {
      // 等自动分段流程结束（轮询短暂等待）
      let wait: number = 0;
      while (this.rotating && wait < 15000) {
        await new Promise<void>((resolve): void => {
          setTimeout((): void => { resolve(); }, 200);
        });
        wait += 200;
      }
    }
    if (this.segIndex > 0 && this.recorder !== null) {
      await this.finalizeActiveSegment();
    } else {
      await this.releaseCurrentSegment(true);
    }
    this.phase = 'done';
    this.segElapsedMs = 0;
    this.updateDeviceStats();
    const total: number = this.segments.length;
    this.notice = total > 0
      ? `录制结束：会话 ${this.sessionId}，共 ${total} 段，总时长 ${formatDurationText(this.elapsedMs)}，可逐段上传`
      : '录制结束：未生成有效分段文件';
    promptAction.showToast({ message: `执法记录仪已结束（${total} 段）` });
    const dstop: Record<string, Object> = {};
    dstop['segments'] = total;
    dstop['durationMs'] = this.elapsedMs;
    stepReporter.step('recorder', 'stopped', this.caseId, this.caseLabel, 'ok', dstop,
      refs1('taskId', this.sessionId));
  }

  private async uploadAll(): Promise<void> {
    if (this.uploading) {
      return;
    }
    if (!(await this.ensureReady())) {
      return;
    }
    if (this.phase === 'recording' || this.phase === 'starting') {
      this.error = '请先结束记录再上传分段视频';
      return;
    }
    if (this.caseId.trim().length === 0) {
      this.error = '请先在采集中心顶部选择关联案件';
      return;
    }
    if (this.segments.length === 0) {
      this.error = '暂无分段录像可上传';
      return;
    }
    const total: number = this.segments.length;
    this.uploading = true;
    this.error = '';
    this.resultText = '';
    let okCount: number = 0;
    let queuedCount: number = 0;
    let failCount: number = 0;
    const dstart: Record<string, Object> = {};
    dstart['segments'] = total;
    stepReporter.step('recorder', 'upload_started', this.caseId, this.caseLabel, 'started', dstart,
      refs1('taskId', this.sessionId));
    try {
      for (let i: number = 0; i < total; i++) {
        const seg: RecSegment = this.segments[i];
        this.progressText = `正在上传第 ${i + 1}/${total} 段（${seg.name}，${formatBytes(seg.size)}）…`;
        if (seg.sha.length !== 64) {
          try {
            seg.sha = await captureService.sha256File(seg.path);
          } catch (e) { /* keep empty */ }
        }
        const now: number = Date.now();
        const title: string = `执法记录仪 ${this.sessionId} 第 ${seg.index}/${total} 段`;
        const device: string = this.deviceName.length > 0 ? this.deviceName : captureService.getDeviceModel();
        const meta: Record<string, Object> = {
          'capture_type': '执法记录仪',
          'device': device,
          'source': 'harmony',
          'watermark_text': buildWatermarkText(this.caseLabel.length > 0 ? this.caseLabel : this.caseId,
            title, formatDateTime(now), device),
          'duration_ms': seg.durationMs,
          'duration_text': formatDurationText(seg.durationMs)
        };
        const dutyFields: Record<string, Object> = buildDutyRecorderMeta(this.sessionId, seg.index, total,
          seg.durationMs, seg.sha, seg.index === total, SEGMENT_MS);
        const dkeys: string[] = Object.keys(dutyFields);
        for (const dk of dkeys) {
          meta[dk] = dutyFields[dk];
        }
        captureService.applyTimeMeta(meta);
        const gps: GpsInfo | null = captureService.getCachedGps();
        if (gps !== null) {
          const g: Record<string, Object> = { 'lat': gps.lat, 'lng': gps.lng, 'acc': gps.acc };
          meta['gps'] = g;
        }
        const req: CaptureUploadReq = {
          caseId: this.caseId.trim(),
          kind: 'video',
          title: title,
          localPath: seg.path,
          mime: 'video/mp4',
          fileName: seg.name,
          meta: meta,
          sha256: seg.sha,
          clientId: `cap_${now}_${Math.floor(Math.random() * 1000000)}`
        };
        try {
          const r: CaptureUploadResult = await captureService.uploadCapture(req);
          if (r.ok) {
            seg.uploaded = true;
            seg.queued = false;
            seg.statusText = `已上传${r.code.length > 0 ? ' · ' + r.code : ''}`;
            okCount++;
          } else if (r.queued) {
            seg.uploaded = true;
            seg.queued = true;
            seg.statusText = r.status === 'failed_manual' ? '需人工处理' : '待同步队列';
            queuedCount++;
          } else {
            seg.uploaded = false;
            seg.queued = false;
            seg.statusText = `失败：${r.message}`;
            failCount++;
          }
        } catch (e) {
          seg.uploaded = false;
          seg.queued = false;
          seg.statusText = `异常：${JSON.stringify(e)}`;
          failCount++;
        }
        this.segments = this.segments.slice();
      }
      if (failCount === 0) {
        this.resultOk = true;
        this.resultWarn = queuedCount > 0;
        this.resultText = `执法记录会话 ${this.sessionId} 已上传 ${total} 段（直传 ${okCount} 段${queuedCount > 0 ? '，待同步 ' + queuedCount + ' 段' : ''}）；` +
          `每段 kind=video 且 meta.duty_recorder 含 session_id / segment_index / segment_total / duration_ms / sha256，最后一段 complete=true`;
        promptAction.showToast({ message: `分段视频已上传（${total} 段）` });
      } else {
        this.resultOk = false;
        this.resultWarn = okCount + queuedCount > 0;
        this.resultText = `会话 ${this.sessionId} 部分段失败：成功 ${okCount + queuedCount}/${total}，失败 ${failCount}，可再次点击上传重试`;
        promptAction.showToast({ message: `录像上传：失败 ${failCount} 段` });
      }
      const dres: Record<string, Object> = {};
      dres['total'] = total;
      dres['ok'] = okCount;
      dres['queued'] = queuedCount;
      dres['failed'] = failCount;
      stepReporter.step('recorder', 'uploaded', this.caseId, this.caseLabel,
        failCount === 0 ? (queuedCount > 0 ? 'queued' : 'ok') : 'failed', dres,
        refs1('taskId', this.sessionId));
    } catch (e) {
      this.resultOk = false;
      this.resultWarn = false;
      this.resultText = `上传异常：${JSON.stringify(e)}`;
      this.error = this.resultText;
      stepReporter.step('recorder', 'uploaded', this.caseId, this.caseLabel, 'failed', undefined,
        refs1('taskId', this.sessionId));
    } finally {
      this.uploading = false;
      this.progressText = '';
    }
  }

  private clearSegments(): void {
    this.segments = [];
    this.elapsedMs = 0;
    this.segElapsedMs = 0;
    this.segIndex = 0;
    this.totalBeforeMs = 0;
    this.sessionId = '';
    this.phase = nextRecorderPhase(this.phase, 'reset');
    this.pendingClear = false;
    this.resultText = '';
    this.notice = '已清空分段列表（沙箱文件仍保留，可在最近采集中查看）';
  }

  private phaseLabel(): string {
    if (this.phase === 'recording') {
      return '● 录制中';
    }
    if (this.phase === 'starting') {
      return '启动中…';
    }
    if (this.phase === 'stopping') {
      return '停止中…';
    }
    if (this.phase === 'done') {
      return '已结束';
    }
    if (this.phase === 'error') {
      return '异常停止';
    }
    return '未开始';
  }

  build() {
    Column({ space: 10 }) {
      Row({ space: 8 }) {
        Text('执法记录仪模式').fontSize(18).fontWeight(FontWeight.Bold).fontColor(Theme.TEXT_PRIMARY).layoutWeight(1)
        Text('返回采集中心').fontSize(11).fontColor(Theme.QUANTUM_BLUE)
          .accessibilityText('返回采集中心')
          .onClick((): void => { this.onDone(); })
      }.width('100%')
      Text(this.caseId.length > 0 ? `关联案件：${this.caseLabel.length > 0 ? this.caseLabel : this.caseId}` : '未选择案件：请返回采集中心顶部选择案件')
        .fontSize(11).fontColor(this.caseId.length > 0 ? Theme.TEXT_SECONDARY : Theme.WARNING).width('100%')

      Flex({ wrap: FlexWrap.Wrap, alignItems: ItemAlign.Center }) {
        Text('录音与记录：执法记录仪（60s 分段录像）').fontSize(11).fontColor(Theme.TEXT_SECONDARY)
          .margin({ right: 8, bottom: 4 })
        Text('切换到环境声（30s WAV）→').fontSize(11).fontColor(Theme.QUANTUM_BLUE)
          .padding({ left: 8, right: 8, top: 5, bottom: 5 })
          .backgroundColor(Theme.GLASS_STRONG).borderRadius(8)
          .margin({ bottom: 4 })
          .accessibilityText('切换到环境声')
          .onClick((): void => { this.onSwitchMode(); })
      }.width('100%')

      Column({ space: 6 }) {
        Text(`状态：${this.phaseLabel()}${this.sessionId.length > 0 ? ' · 会话 ' + this.sessionId : ''}`)
          .fontSize(13).fontWeight(FontWeight.Medium).fontColor(Theme.TEXT_PRIMARY).width('100%')
        Text(`已录总时长：${formatDurationText(this.elapsedMs)} · 当前段：第 ${Math.max(1, this.segIndex)} 段（段内 ${formatDurationText(this.segElapsedMs)} / 01:00）`)
          .fontSize(12).fontColor(Theme.TEXT_SECONDARY).width('100%')
        Text(`已完成分段：${this.segments.length} 段 · 存储剩余：${this.freeText.length > 0 ? this.freeText : '读取中…'} · 电量：${this.batteryText.length > 0 ? this.batteryText : '读取中…'}`)
          .fontSize(11).fontColor(Theme.TEXT_SECONDARY).width('100%')
        Text('真实分段：CameraKit 相机输入 + MediaKit AVRecorder 录像，每 60 秒自动结束当前段并立即开始下一段；需相机与麦克风权限。')
          .fontSize(9).fontColor(Theme.TEXT_TERTIARY).width('100%')
      }
      .width('100%').padding(10).backgroundColor(Theme.GLASS_CARD).borderRadius(12)
      .border({ width: 1, color: Theme.GLASS_BORDER })

      if (this.phase !== 'recording' && this.phase !== 'starting' && this.phase !== 'stopping') {
        Button(this.phase === 'idle' || this.phase === 'done' || this.phase === 'error' ? '开始记录（每 60 秒自动分段）' : '开始记录')
          .width('100%').height(48).type(ButtonType.Capsule)
          .backgroundColor(Theme.QUANTUM_BLUE).fontColor('#FFFFFF')
          .enabled(!this.uploading)
          .accessibilityText('开始执法记录仪录制')
          .onClick((): void => { void this.startRecording(); })
      }
      if (this.phase === 'recording' || this.phase === 'starting') {
        Button('结束记录')
          .width('100%').height(48).type(ButtonType.Capsule)
          .backgroundColor(Theme.ERROR).fontColor('#FFFFFF')
          .accessibilityText('结束执法记录仪录制')
          .onClick((): void => { void this.stopRecording(); })
      }

      if (this.segments.length > 0) {
        Text(`分段列表（按段号，共 ${this.segments.length} 段）`).fontSize(11).fontColor(Theme.TEXT_SECONDARY).width('100%')
        ForEach(this.segments, (seg: RecSegment) => {
          Row({ space: 8 }) {
            Text(`#${seg.index}`).fontSize(11).fontColor('#FFFFFF').backgroundColor(Theme.QUANTUM_BLUE)
              .borderRadius(6).padding({ left: 6, right: 6, top: 2, bottom: 2 })
            Column({ space: 1 }) {
              Text(seg.name).fontSize(11).fontColor(Theme.TEXT_PRIMARY).width('100%')
                .maxLines(1).textOverflow({ overflow: TextOverflow.Ellipsis })
              Text(`${formatDurationText(seg.durationMs)} · ${formatBytes(seg.size)} · SHA ${seg.sha.length > 0 ? seg.sha.substring(0, 10) + '…' : '失败'}`)
                .fontSize(9).fontColor(Theme.TEXT_TERTIARY).width('100%')
              Text(seg.statusText).fontSize(9)
                .fontColor(seg.queued ? Theme.WARNING : (seg.uploaded ? Theme.SUCCESS : Theme.TEXT_TERTIARY)).width('100%')
            }.layoutWeight(1)
          }
          .width('100%').padding(8).backgroundColor(Theme.GLASS_CARD).borderRadius(10)
          .border({ width: 1, color: Theme.GLASS_BORDER })
        }, (seg: RecSegment): string => `${seg.index}_${seg.path}_${seg.uploaded}_${seg.statusText}`)

        Button(this.uploading ? '上传中…' : `上传全部分段（${this.segments.length} 段，kind=video）`)
          .width('100%').height(48).type(ButtonType.Capsule)
          .backgroundColor(Theme.ACCENT_PURPLE).fontColor('#FFFFFF')
          .enabled(!this.uploading && this.phase !== 'recording' && this.phase !== 'starting')
          .accessibilityText('上传执法记录分段视频')
          .onClick((): void => { void this.uploadAll(); })

        if (!this.pendingClear) {
          Button('清空分段列表')
            .width('100%').height(48).type(ButtonType.Capsule)
            .backgroundColor(Theme.GLASS_STRONG).fontColor(Theme.TEXT_PRIMARY)
            .enabled(!this.uploading && this.phase !== 'recording' && this.phase !== 'starting')
            .accessibilityText('清空分段列表')
            .onClick((): void => { this.pendingClear = true; })
        } else {
          Column({ space: 4 }) {
            Text(`确认清空 ${this.segments.length} 段录像列表？未上传的分段将无法通过本页上传（沙箱文件仍保留）`).fontSize(11)
              .fontColor(Theme.WARNING).width('100%')
            Row({ space: 8 }) {
              Button('取消').layoutWeight(1).height(48).type(ButtonType.Capsule)
                .backgroundColor(Theme.GLASS_STRONG).fontColor(Theme.TEXT_PRIMARY).fontSize(12)
                .onClick((): void => { this.pendingClear = false; })
              Button('确认清空').layoutWeight(1).height(48).type(ButtonType.Capsule)
                .backgroundColor(Theme.ERROR).fontColor('#FFFFFF').fontSize(12)
                .accessibilityText('确认清空分段列表')
                .onClick((): void => { this.clearSegments(); })
            }.width('100%')
          }.width('100%').padding(8).backgroundColor('rgba(239,68,68,0.08)').borderRadius(8)
        }
      }

      if (this.progressText.length > 0) {
        Text(this.progressText).fontSize(11).fontColor(Theme.QUANTUM_BLUE).width('100%')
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
