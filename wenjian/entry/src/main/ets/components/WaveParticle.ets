// 波形粒子：Canvas 实时绘制动态音 wave + 能量粒子，表现"正在听"。
import { Theme } from '../theme/Theme';

@Component
export struct WaveParticle {
  @Prop active: boolean = false;
  @Prop energy: number = 0.3;
  @Prop barCount: number = 48;

  private ctx: CanvasRenderingContext2D = new CanvasRenderingContext2D(new RenderingContextSettings(true));
  private timer: number = -1;
  private phase: number = 0;
  private frame: number = 0;

  aboutToAppear(): void {
    this.timer = setInterval((): void => {
      this.frame++;
      if (!this.active && this.frame % 3 !== 0) {
        return;
      }
      this.phase += this.active ? 0.16 : 0.04;
      this.draw();
    }, 33);
  }

  aboutToDisappear(): void {
    if (this.timer >= 0) {
      clearInterval(this.timer);
      this.timer = -1;
    }
  }

  build() {
    Canvas(this.ctx)
      .width('100%')
      .height(120)
      .backgroundColor(Color.Transparent)
      .onReady((): void => { this.draw(); })
  }

  private draw(): void {
    const ctx = this.ctx;
    const w: number = ctx.width;
    const h: number = ctx.height;
    ctx.clearRect(0, 0, w, h);

    const grad = ctx.createLinearGradient(0, 0, w, 0);
    grad.addColorStop(0, Theme.QUANTUM_BLUE);
    grad.addColorStop(0.5, Theme.ENERGY_CYAN);
    grad.addColorStop(1, Theme.ACCENT_PURPLE);
    ctx.strokeStyle = grad;
    ctx.lineWidth = 3;
    ctx.beginPath();

    const amp: number = this.active ? Math.max(0.25, this.energy) : 0.08;
    const n: number = Math.max(8, this.barCount);
    for (let i: number = 0; i <= n; i++) {
      const x: number = (i / n) * w;
      const wave: number = Math.sin(i * 0.45 + this.phase) * 0.55 +
        Math.sin(i * 0.17 - this.phase * 0.6) * 0.45;
      const y: number = h / 2 + wave * amp * h * 0.42;
      if (i === 0) {
        ctx.moveTo(x, y);
      } else {
        ctx.lineTo(x, y);
      }
    }
    ctx.stroke();

    // 能量粒子：沿波形分布，随相位闪烁
    ctx.fillStyle = Theme.ENERGY_CYAN;
    for (let i: number = 0; i < n; i += 3) {
      const px: number = (i / n) * w;
      const wave: number = Math.sin(i * 0.45 + this.phase) * 0.55 +
        Math.sin(i * 0.17 - this.phase * 0.6) * 0.45;
      const py: number = h / 2 + wave * amp * h * 0.42;
      const r: number = 1.5 + Math.abs(Math.sin(this.phase + i)) * 2.5 * amp;
      ctx.globalAlpha = 0.35 + 0.5 * Math.abs(Math.sin(this.phase * 1.4 + i));
      ctx.beginPath();
      ctx.arc(px, py, r, 0, Math.PI * 2);
      ctx.fill();
    }
    ctx.globalAlpha = 1;
  }
}
