// 扫描实时预览：XComponent 原生 Surface 直通（30fps 低延迟），Canvas 叠加特征点
import scanModule from 'libscan3d.so';

interface ScanStats {
  width: number;
  height: number;
  tracking: number;
  featureCount: number;
  frameCount: number;
  maxReached: boolean;
  reconStatus: number;
}

interface PreviewModule {
  setPreviewSurface: (surfaceId: string) => boolean;
  clearPreviewSurface: () => void;
  getOverlayPoints: () => Float32Array;
  getStats: () => ScanStats;
}

@Component
export struct CameraPreviewCanvas {
  @Prop @Watch('onActiveChanged') active: boolean = false;
  @State trackingState: number = 2;
  @State featureCount: number = 0;
  @State frameCount: number = 0;
  @State maxReached: boolean = false;

  private settings: RenderingContextSettings = new RenderingContextSettings(true);
  private ctx: CanvasRenderingContext2D = new CanvasRenderingContext2D(this.settings);
  private timer: number = -1;
  private updating: boolean = false;
  private points: Float32Array = new Float32Array(0);
  private surfaceOn: boolean = false;
  private xc: XComponentController = new XComponentController();

  aboutToAppear(): void {
    if (this.active) {
      this.start();
    }
  }

  aboutToDisappear(): void {
    this.stop();
    try { (scanModule as PreviewModule).clearPreviewSurface(); } catch (e) {}
    this.surfaceOn = false;
  }

  private onActiveChanged(): void {
    if (this.active) {
      this.start();
    } else {
      this.stop();
      try { (scanModule as PreviewModule).clearPreviewSurface(); } catch (e) {}
      this.surfaceOn = false;
    }
  }

  private start(): void {
    if (this.timer >= 0 || !this.active) return;
    // 200ms：叠加点与计数刷新；相机画面由原生 Surface 以 30fps 直通，不受此频率限制
    this.timer = setInterval((): void => { this.update(); }, 200);
  }

  private stop(): void {
    if (this.timer >= 0) {
      clearInterval(this.timer);
      this.timer = -1;
    }
  }

  private update(): void {
    if (!this.active || this.updating) return;
    this.updating = true;
    try {
      const mod = scanModule as PreviewModule;
      const f: ScanStats = mod.getStats();
      if (this.trackingState !== f.tracking) this.trackingState = f.tracking;
      if (this.featureCount !== f.featureCount) this.featureCount = f.featureCount;
      if (this.frameCount !== f.frameCount) this.frameCount = f.frameCount;
      if (this.maxReached !== f.maxReached) this.maxReached = f.maxReached;
      this.points = mod.getOverlayPoints();
    } catch (e) {
      // 预览失败不阻塞扫描主流程
    } finally {
      this.updating = false;
      this.drawPoints();
    }
  }

  private drawPoints(): void {
    const w: number = this.ctx.width > 0 ? this.ctx.width : 360;
    const h: number = this.ctx.height > 0 ? this.ctx.height : 270;
    this.ctx.clearRect(0, 0, w, h);
    const total: number = Math.floor(this.points.length / 2);
    if (total < 1) return;
    // 限制数量并合并为单次路径填充
    const step: number = total > 240 ? Math.ceil(total / 240) : 1;
    this.ctx.fillStyle = '#4dd6ff';
    this.ctx.beginPath();
    for (let i = 0; i < total; i += step) {
      const px = this.points[i * 2] * w;
      const py = this.points[i * 2 + 1] * h;
      this.ctx.moveTo(px + 1.5, py);
      this.ctx.arc(px, py, 1.5, 0, Math.PI * 2);
    }
    this.ctx.fill();
  }

  build() {
    Column() {
      Stack() {
        XComponent({
          id: 'scanPreviewSurface',
          type: XComponentType.SURFACE,
          controller: this.xc
        })
          .width('100%')
          .height('100%')
          .onLoad((): void => {
            try {
              const ok: boolean = (scanModule as PreviewModule).setPreviewSurface(this.xc.getXComponentSurfaceId());
              this.surfaceOn = ok;
            } catch (e) {
              this.surfaceOn = false;
            }
          })
          .onDestroy((): void => {
            try { (scanModule as PreviewModule).clearPreviewSurface(); } catch (e) {}
            this.surfaceOn = false;
          })
        Canvas(this.ctx)
          .width('100%')
          .height('100%')
      }
      .width('100%')
      .aspectRatio(3 / 4)
      .borderRadius(16)
      .clip(true)
      .backgroundColor('#0b1420')

      Row({ space: 10 }) {
        Text(this.trackingState === 0 ? '● 跟踪正常' : '○ 跟踪中…')
          .fontSize(11)
          .fontColor(this.trackingState === 0 ? '#4ade80' : '#fbbf24')
        Text(`特征点 ${this.featureCount}`)
          .fontSize(11).fontColor('#4dd6ff')
        Text(`帧 ${this.frameCount}`)
          .fontSize(11).fontColor('#aeb6c8')
        if (this.maxReached) {
          Text('已达上限')
            .fontSize(11).fontColor('#f87171')
        }
        Blank()
      }
      .width('100%')
      .margin({ top: 6 })
    }
    .width('100%')
  }
}
