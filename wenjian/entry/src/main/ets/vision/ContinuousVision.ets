// 连续大屏识别：常开相机会话（CameraKit）+ 定时抓帧 + 端侧 OCR（Core Vision Kit）。
// 仅本机处理：帧不出设备；识别文本去重后回调，供纪要/思维图实时增量更新。
import { camera } from '@kit.CameraKit';
import { textRecognition } from '@kit.CoreVisionKit';
import { image } from '@kit.ImageKit';
import { common, abilityAccessCtrl, Permissions } from '@kit.AbilityKit';
import { BusinessError } from '@kit.BasicServicesKit';
import { util } from '@kit.ArkTS';
import { SceneUnderstanding } from './SceneUnderstanding';

export interface VisionStartResult {
  ok: boolean;
  reason: string;
  detail: string;
}

export class ContinuousVision {
  private photo: camera.PhotoOutput | null = null;
  private session: camera.CaptureSession | null = null;
  private input: camera.CameraInput | null = null;
  private preview: camera.PreviewOutput | null = null;
  private receiver: image.ImageReceiver | null = null;
  private surfaceId: string = '';
  private ocrReady: boolean = false;
  private timer: number = -1;
  private lastText: string = '';
  private running: boolean = false;
  private onText: (text: string) => void = (_text: string): void => {};
  private ctx: common.UIAbilityContext | null = null;
  private cb: (text: string) => void = (_text: string): void => {};
  private cameraCount: number = 0;
  private previewRatio: number = 16 / 9;
  private currentIndex: number = 0;
  private indexInit: boolean = false;
  private frameCount: number = 0;
  private labels: string[] = [];

  isRunning(): boolean {
    return this.running;
  }

  setPreviewSurface(surfaceId: string): void {
    this.surfaceId = surfaceId;
  }

  async requestPermission(context: common.UIAbilityContext): Promise<boolean> {
    const at: abilityAccessCtrl.AtManager = abilityAccessCtrl.createAtManager();
    const perms: Permissions[] = ['ohos.permission.CAMERA'];
    const result = await at.requestPermissionsFromUser(context, perms);
    console.info(`[Camera] auth=${JSON.stringify(result)}`);
    if (result.authResults.length > 0 && result.authResults[0] === 0) {
      return true;
    }
    try {
      const settings: number[] = await at.requestPermissionOnSetting(context, perms);
      return settings.length > 0 && settings[0] === 0;
    } catch (e) {
      console.error(`[ContinuousVision] setting dialog: ${JSON.stringify(e)}`);
      return false;
    }
  }

  async start(context: common.UIAbilityContext, onText: (text: string) => void): Promise<VisionStartResult> {
    if (this.running) {
      return { ok: true, reason: '', detail: '' };
    }
    this.onText = onText;
    this.ctx = context;
    this.cb = onText;
    try {
      const granted: boolean = await this.requestPermission(context);
      if (!granted) {
        return { ok: false, reason: 'permission', detail: 'CAMERA denied' };
      }
      const mgr: camera.CameraManager = camera.getCameraManager(context);
      const devices: camera.CameraDevice[] = mgr.getSupportedCameras();
      if (devices.length === 0) {
        return { ok: false, reason: 'no_camera', detail: 'getSupportedCameras=0' };
      }
      this.cameraCount = devices.length;
      this.labels = [];
      for (const d of devices) {
        if (d.cameraPosition === camera.CameraPosition.CAMERA_POSITION_BACK) {
          this.labels.push('后置');
        } else if (d.cameraPosition === camera.CameraPosition.CAMERA_POSITION_FRONT) {
          this.labels.push('前置');
        } else {
          this.labels.push('外接');
        }
      }
      if (!this.indexInit) {
        for (let i: number = 0; i < devices.length; i++) {
          if (devices[i].cameraPosition === camera.CameraPosition.CAMERA_POSITION_BACK) {
            this.currentIndex = i;
            break;
          }
        }
        this.indexInit = true;
      }
      if (this.currentIndex >= devices.length) {
        this.currentIndex = 0;
      }
      const order: number[] = [];
      for (let k: number = 0; k < devices.length; k++) {
        order.push((this.currentIndex + k) % devices.length);
      }
      let last: VisionStartResult = { ok: false, reason: 'error', detail: 'no attempt' };
      const errors: string[] = [];
      for (const idx of order) {
        for (const usePreview of [true, false]) {
          last = await this.attempt(mgr, devices[idx], usePreview);
          if (last.ok) {
            this.currentIndex = idx;
            return last;
          }
          errors.push(last.detail);
        }
      }
      return { ok: false, reason: 'error', detail: errors.join(' || ').substring(0, 260) };
    } catch (e) {
      console.error(`[ContinuousVision] start failed: ${JSON.stringify(e)}`);
      await this.stop();
      return { ok: false, reason: 'error', detail: JSON.stringify(e).substring(0, 140) };
    }
  }

  /** 单个摄像头 + 指定是否带预览的一次尝试 */
  private async attempt(mgr: camera.CameraManager, dev: camera.CameraDevice,
    usePreview: boolean): Promise<VisionStartResult> {
    let step: string = 'capability';
    try {
      const cap: camera.CameraOutputCapability =
        mgr.getSupportedOutputCapability(dev, camera.SceneMode.NORMAL_PHOTO);
      if (cap.photoProfiles.length === 0) {
        return { ok: false, reason: 'no_profile', detail: `${dev.cameraId} photoProfiles=0` };
      }
      step = 'input';
      const input: camera.CameraInput = mgr.createCameraInput(dev);
      // 先挂到实例字段，失败时 stop() 才能释放（否则尝试下一个镜头/预览模式会泄漏）
      this.input = input;
      step = 'open';
      await input.open();
      step = 'photo';
      const pickedPhoto: camera.Profile | null =
        ContinuousVision.bestProfile(cap.photoProfiles, 1280, 720);
      const bestProfile: camera.Profile = pickedPhoto !== null ? pickedPhoto : cap.photoProfiles[0];
      step = 'receiver';
      const size: image.Size = {
        width: bestProfile.size.width, height: bestProfile.size.height
      };
      this.receiver = await image.createImageReceiver(size, image.ImageFormat.JPEG, 2);
      const receiverSurface: string = await this.receiver.getReceivingSurfaceId();
      this.receiver.on('imageArrival', (): void => { this.readImage(); });
      step = 'photo';
      const photo: camera.PhotoOutput = mgr.createPhotoOutput(bestProfile, receiverSurface);
      this.photo = photo;
      step = 'session';
      const session: camera.CaptureSession = mgr.createCaptureSession();
      this.session = session;
      session.beginConfig();
      session.addInput(input);
      session.addOutput(photo);
      if (usePreview && this.surfaceId.length > 0 && cap.previewProfiles.length > 0) {
        step = 'preview';
        const pickedPreview: camera.Profile | null =
          ContinuousVision.bestProfile(cap.previewProfiles, 1280, 720);
        const focus: camera.Profile = pickedPreview !== null ? pickedPreview : cap.previewProfiles[0];
        this.previewRatio = focus.size.width / focus.size.height;
        const preview: camera.PreviewOutput =
          mgr.createPreviewOutput(focus, this.surfaceId);
        session.addOutput(preview);
        this.preview = preview;
      }
      step = 'commit';
      await session.commitConfig();
      step = 'start';
      await session.start();
      try {
        await textRecognition.init();
        this.ocrReady = true;
      } catch (e) {
        this.ocrReady = false;
        console.error(`[ContinuousVision] ocr init skipped: ${JSON.stringify(e)}`);
      }
      this.running = true;
      this.timer = setInterval((): void => { this.captureOnce(); }, 9000);
      this.captureOnce();
      console.info(`[ContinuousVision] started ${dev.cameraId} preview=${usePreview} ${bestProfile.size.width}x${bestProfile.size.height}`);
      return { ok: true, reason: '', detail: '' };
    } catch (e) {
      console.error(`[ContinuousVision] ${dev.cameraId} preview=${usePreview} step=${step}: ${JSON.stringify(e)}`);
      await this.stop();
      return {
        ok: false, reason: 'error',
        detail: `${dev.cameraId} ${step} 预览=${usePreview}: ${JSON.stringify(e)}`
      };
    }
  }

  private captureOnce(): void {
    if (this.photo === null) {
      return;
    }
    this.photo.capture().catch((e: BusinessError): void => {
      console.error(`[ContinuousVision] capture error: ${e.code} ${e.message}`);
    });
  }

  private readImage(): void {
    if (this.receiver === null) {
      return;
    }
    this.receiver.readNextImage((err: BusinessError, img: image.Image): void => {
      if (err !== undefined && err !== null) {
        return;
      }
      img.getComponent(image.ComponentType.JPEG).then((comp: image.Component): void => {
        // 等 OCR 使用完缓冲区后再释放帧，避免 use-after-release
        this.handleBuffer(comp.byteBuffer).then((): void => {
          try {
            img.release();
          } catch (re) { /* ignore */ }
        }).catch((he: Object): void => {
          try {
            img.release();
          } catch (re) { /* ignore */ }
        });
      }).catch((e: BusinessError): void => {
        console.error(`[ContinuousVision] component: ${e.code}`);
        try {
          img.release();
        } catch (re) { /* ignore */ }
      });
    });
  }

  private async handlePhoto(p: camera.Photo): Promise<void> {
    try {
      const comp: image.Component = await p.main.getComponent(image.ComponentType.JPEG);
      await this.handleBuffer(comp.byteBuffer);
    } finally {
      await p.release();
    }
  }

  private async handleBuffer(buffer: ArrayBuffer): Promise<void> {
    let src: image.ImageSource | null = null;
    let pm: image.PixelMap | null = null;
    try {
      let text: string = '';
      if (this.ocrReady) {
        src = image.createImageSource(buffer);
        pm = await src.createPixelMap();
        const r: textRecognition.TextRecognitionResult =
          await textRecognition.recognizeText({ pixelMap: pm });
        text = r.value.trim();
      }
      this.frameCount++;
      if (SceneUnderstanding.available() && this.frameCount % 3 === 0) {
        const b64: string =
          new util.Base64Helper().encodeToStringSync(new Uint8Array(buffer));
        const scene: string = await SceneUnderstanding.analyze(b64);
        if (scene.length > 0) {
          text = text.length > 0 ? `${text}\n[场景] ${scene}` : `[场景] ${scene}`;
        }
      }
      if (text.length >= 8 && text !== this.lastText) {
        this.lastText = text;
        this.onText(text);
      }
    } catch (e) {
      console.error(`[ContinuousVision] ocr error: ${JSON.stringify(e)}`);
    } finally {
      if (pm !== null) {
        try {
          await pm.release();
        } catch (e2) { /* ignore */ }
      }
      if (src !== null) {
        try {
          await src.release();
        } catch (e3) { /* ignore */ }
      }
    }
  }

  private static bestProfile(profiles: camera.Profile[], minW: number, minH: number): camera.Profile | null {
    if (profiles.length === 0) {
      return null;
    }
    let best: camera.Profile | null = null;
    let bestPx: number = 0;
    for (const p of profiles) {
      const px: number = p.size.width * p.size.height;
      if (p.size.width >= minW && p.size.height >= minH && px > bestPx) {
        bestPx = px;
        best = p;
      }
    }
    if (best !== null) {
      return best;
    }
    for (const p of profiles) {
      const px: number = p.size.width * p.size.height;
      if (px > bestPx) {
        bestPx = px;
        best = p;
      }
    }
    return best;
  }

  async preferredRatio(context: common.UIAbilityContext): Promise<number> {
    try {
      const mgr: camera.CameraManager = camera.getCameraManager(context);
      const devs: camera.CameraDevice[] = mgr.getSupportedCameras();
      for (const d of devs) {
        const cap: camera.CameraOutputCapability =
          mgr.getSupportedOutputCapability(d, camera.SceneMode.NORMAL_PHOTO);
        const p: camera.Profile | null = ContinuousVision.bestProfile(cap.previewProfiles, 1280, 720);
        if (p !== null) {
          return p.size.width / p.size.height;
        }
      }
    } catch (e) {
      console.error(`[ContinuousVision] ratio: ${JSON.stringify(e)}`);
    }
    return 16 / 9;
  }

  getPreviewRatio(): number {
    return this.previewRatio;
  }

  getCameraCount(): number {
    return this.cameraCount;
  }

  cameraLabel(): string {
    if (this.cameraCount === 0) {
      return '无镜头';
    }
    const name: string = this.currentIndex < this.labels.length ? this.labels[this.currentIndex] : '镜头';
    return `${name} ${this.currentIndex + 1}/${this.cameraCount}`;
  }

  async switchCamera(): Promise<boolean> {
    if (!this.running || this.ctx === null) {
      return false;
    }
    const ctx: common.UIAbilityContext = this.ctx;
    const cb: (text: string) => void = this.cb;
    this.currentIndex = (this.currentIndex + 1) % Math.max(1, this.cameraCount);
    await this.stop();
    const res: VisionStartResult = await this.start(ctx, cb);
    return res.ok;
  }

  async stop(): Promise<void> {
    this.running = false;
    if (this.timer >= 0) {
      clearInterval(this.timer);
      this.timer = -1;
    }
    if (this.ocrReady) {
      try {
        await textRecognition.release();
      } catch (e) {
        console.error(`[ContinuousVision] release ocr: ${JSON.stringify(e)}`);
      }
    }
    this.ocrReady = false;
    try {
      if (this.session !== null) {
        await this.session.stop();
        await this.session.release();
      }
    } catch (e) {
      console.error(`[ContinuousVision] stop session: ${JSON.stringify(e)}`);
    }
    try {
      if (this.photo !== null) {
        await this.photo.release();
      }
      if (this.preview !== null) {
        await this.preview.release();
      }
    } catch (e) {
      console.error(`[ContinuousVision] release outputs: ${JSON.stringify(e)}`);
    }
    try {
      if (this.receiver !== null) {
        await this.receiver.release();
      }
    } catch (e) {
      console.error(`[ContinuousVision] release receiver: ${JSON.stringify(e)}`);
    }
    this.receiver = null;
    try {
      if (this.input !== null) {
        await this.input.close();
      }
    } catch (e) {
      console.error(`[ContinuousVision] close input: ${JSON.stringify(e)}`);
    }
    this.photo = null;
    this.session = null;
    this.input = null;
    this.preview = null;
    this.lastText = '';
  }
}

export const continuousVision: ContinuousVision = new ContinuousVision();
