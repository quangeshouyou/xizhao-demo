// 动态交互思维图：浅色玻璃风格，曲线连线 + 节点光晕 + 生长动画 + 点击聚焦。
import { MindNode } from '../data/Models';
import { Theme } from '../theme/Theme';

interface NodePos {
  x: number;
  y: number;
  r: number;
  a: number;
}

@Component
export struct MindMapView {
  @Link nodes: MindNode[];
  /** 外部可见性控制（Index 当前 tab）；不可见时暂停重绘 */
  @Prop @Watch('onActiveChanged') active: boolean = true;
  @State private focusLabel: string = '';
  @State private focusSources: number = 0;

  private ctx: CanvasRenderingContext2D = new CanvasRenderingContext2D(new RenderingContextSettings(true));
  private timer: number = -1;
  private phase: number = 0;
  private born: Map<string, number> = new Map<string, number>();
  private lastPos: NodePos[] = [];
  private lastIds: string[] = [];
  private focusId: string = '';
  private zoom: number = 1;
  private offsetX: number = 0;
  private offsetY: number = 0;
  private baseZoom: number = 1;
  private baseX: number = 0;
  private baseY: number = 0;
  private offsets: Map<string, NodePos> = new Map<string, NodePos>();
  private dragBaseX: number = 0;
  private dragBaseY: number = 0;
  private areaVisible: boolean = true;

  aboutToAppear(): void {
    const now: number = Date.now();
    for (const n of this.nodes) {
      this.born.set(n.id, now);
    }
    this.startTimer();
  }

  aboutToDisappear(): void {
    this.stopTimer();
  }

  private onActiveChanged(): void {
    if (this.active && this.areaVisible) {
      this.startTimer();
    } else {
      this.stopTimer();
    }
  }

  private onAreaVisible(visible: boolean): void {
    this.areaVisible = visible;
    if (visible && this.active) {
      this.startTimer();
    } else if (!visible) {
      this.stopTimer();
    }
  }

  private startTimer(): void {
    if (this.timer >= 0) {
      return;
    }
    this.timer = setInterval((): void => {
      if (!this.active || !this.areaVisible) {
        return;
      }
      this.phase += 0.006;
      this.draw();
    }, 33);
  }

  private stopTimer(): void {
    if (this.timer >= 0) {
      clearInterval(this.timer);
      this.timer = -1;
    }
  }

  build() {
    Column({ space: 8 }) {
      Canvas(this.ctx)
        .width('100%')
        .layoutWeight(1)
        .backgroundColor(Color.Transparent)
        .onReady((): void => { this.draw(); })
        .onClick((event: ClickEvent): void => { this.pick(event.x, event.y); })
        .gesture(
          GestureGroup(GestureMode.Parallel,
            PanGesture({ fingers: 1, distance: 1 })
              .onActionStart((): void => {
                this.baseX = this.offsetX;
                this.baseY = this.offsetY;
                if (this.focusId.length > 0) {
                  const cur: NodePos | undefined = this.offsets.get(this.focusId);
                  this.dragBaseX = cur !== undefined ? cur.x : 0;
                  this.dragBaseY = cur !== undefined ? cur.y : 0;
                }
              })
              .onActionUpdate((event: GestureEvent): void => {
                if (this.focusId.length > 0) {
                  const next: NodePos = {
                    x: this.dragBaseX + event.offsetX / this.zoom,
                    y: this.dragBaseY + event.offsetY / this.zoom,
                    r: 0, a: 1
                  };
                  this.offsets.set(this.focusId, next);
                } else {
                  this.offsetX = this.baseX + event.offsetX;
                  this.offsetY = this.baseY + event.offsetY;
                }
              }),
            PinchGesture({ fingers: 2 })
              .onActionStart((): void => {
                this.baseZoom = this.zoom;
              })
              .onActionUpdate((event: GestureEvent): void => {
                const next: number = this.baseZoom * event.scale;
                this.zoom = next < 0.6 ? 0.6 : (next > 2.6 ? 2.6 : next);
              }),
            TapGesture({ count: 2 })
              .onAction((): void => {
                this.zoom = 1;
                this.offsetX = 0;
                this.offsetY = 0;
                this.offsets.clear();
              })
          )
        )

      if (this.focusLabel.length > 0) {
        Row({ space: 8 }) {
          Circle()
            .width(7)
            .height(7)
            .fill(Theme.ENERGY_CYAN)
          Text(this.focusLabel)
            .fontSize(12)
            .fontColor(Theme.TEXT_PRIMARY)
            .maxLines(1)
            .textOverflow({ overflow: TextOverflow.Ellipsis })
            .layoutWeight(1)
          Text(`${this.focusSources} 条来源`)
            .fontSize(10)
            .fontColor(Theme.TEXT_SECONDARY)
        }
        .width('100%')
        .padding({ left: 10, right: 10, top: 7, bottom: 7 })
        .backgroundColor(Theme.GLASS_STRONG)
        .borderRadius(12)
        .border({ width: 1, color: Theme.GLASS_BORDER })
        .transition(TransitionEffect.OPACITY.combine(TransitionEffect.translate({ y: 8 })))
      }
    }
    .width('100%')
    .height('100%')
    .onVisibleAreaChange([0.0, 0.01], (isVisible: boolean, currentRatio: number): void => {
      this.onAreaVisible(isVisible && currentRatio > 0);
    })
  }

  private pick(px: number, py: number): void {
    const w: number = this.ctx.width;
    const h: number = this.ctx.height;
    const lx: number = (px - (w / 2 + this.offsetX)) / this.zoom + w / 2;
    const ly: number = (py - (h / 2 + this.offsetY)) / this.zoom + h / 2;
    let best: number = -1;
    let bestD: number = 9999;
    for (let i: number = 0; i < this.lastPos.length; i++) {
      const p: NodePos = this.lastPos[i];
      const d: number = Math.hypot(lx - p.x, ly - p.y);
      if (d < p.r + 16 && d < bestD) {
        bestD = d;
        best = i;
      }
    }
    if (best >= 0) {
      const idx: number = this.nodes.findIndex((n: MindNode) => n.id === this.lastIds[best]);
      if (idx >= 0) {
        this.focusId = this.nodes[idx].id;
        this.focusLabel = this.nodes[idx].label;
        this.focusSources = this.nodes[idx].sources.length;
      }
    } else {
      this.focusId = '';
      this.focusLabel = '';
      this.focusSources = 0;
    }
  }

  private draw(): void {
    const ctx = this.ctx;
    const w: number = ctx.width;
    const h: number = ctx.height;
    if (w < 4 || h < 4) {
      return;
    }
    ctx.clearRect(0, 0, w, h);
    ctx.save();
    ctx.translate(w / 2 + this.offsetX, h / 2 + this.offsetY);
    ctx.scale(this.zoom, this.zoom);
    ctx.translate(-w / 2, -h / 2);
    const nodes: MindNode[] = this.nodes;
    const n: number = nodes.length;
    this.lastPos = [];
    this.lastIds = [];
    if (n === 0) {
      // 空图提前返回前必须配对 restore，否则 save 栈持续累积导致后续平移/缩放变换叠加错乱
      ctx.restore();
      return;
    }

    const cx: number = w / 2;
    const cy: number = h / 2;
    const R: number = Math.min(w, h) * 0.34;
    const now: number = Date.now();
    const pos: NodePos[] = [];

    for (let i: number = 0; i < n; i++) {
      const node: MindNode = nodes[i];
      if (!this.born.has(node.id)) {
        this.born.set(node.id, now);
      }
      let x: number = cx;
      let y: number = cy;
      if (i > 0) {
        const angle: number = (i / n) * Math.PI * 2 + this.phase * 0.35;
        const radius: number = R * (0.72 + 0.28 * Math.sin(this.phase * 0.8 + i));
        x = cx + Math.cos(angle) * radius;
        y = cy + Math.sin(angle) * radius;
      } else {
        x = cx;
        y = cy + Math.sin(this.phase) * 4;
      }
      const off: NodePos | undefined = this.offsets.get(node.id);
      if (off !== undefined) {
        x += off.x;
        y += off.y;
      }
      const birth: number = this.born.get(node.id) ?? now;
      const age: number = Math.min(1, (now - birth) / 520);
      const base: number = i === 0 ? 30 : (node.isKey ? 18 : 12);
      const r: number = base * (0.55 + 0.45 * age) * (1 + 0.05 * Math.sin(this.phase * 1.6 + i));
      const p: NodePos = { x: x, y: y, r: r, a: age };
      pos.push(p);
      this.lastPos.push(p);
      this.lastIds.push(node.id);
    }

    // 连线
    for (let i: number = 1; i < n; i++) {
      const child: MindNode = nodes[i];
      let pi: number = nodes.findIndex((x: MindNode) => x.id === child.parentId);
      if (pi < 0) {
        pi = 0;
      }
      const p: NodePos = pos[pi];
      const c: NodePos = pos[i];
      const grad: CanvasGradient = ctx.createLinearGradient(p.x, p.y, c.x, c.y);
      grad.addColorStop(0, Theme.QUANTUM_BLUE);
      grad.addColorStop(1, Theme.ACCENT_PURPLE);
      ctx.strokeStyle = grad;
      ctx.lineWidth = 1.1 + c.a * 1.3;
      ctx.globalAlpha = 0.10 + 0.24 * c.a;
      ctx.beginPath();
      ctx.moveTo(p.x, p.y);
      const mx: number = (p.x + c.x) / 2;
      const my: number = (p.y + c.y) / 2 - 16;
      ctx.quadraticCurveTo(mx, my, c.x, c.y);
      ctx.stroke();
    }

    // 节点
    for (let i: number = 0; i < n; i++) {
      const node: MindNode = nodes[i];
      const p: NodePos = pos[i];

      // 光晕
      ctx.globalAlpha = 0.10 * p.a;
      ctx.fillStyle = i === 0 ? Theme.ACCENT_PURPLE : Theme.QUANTUM_BLUE;
      ctx.beginPath();
      ctx.arc(p.x, p.y, p.r * 1.9, 0, Math.PI * 2);
      ctx.fill();

      // 节点渐变
      const g: CanvasGradient = ctx.createLinearGradient(p.x - p.r, p.y - p.r, p.x + p.r, p.y + p.r);
      g.addColorStop(0, i === 0 ? Theme.ACCENT_PURPLE : Theme.QUANTUM_BLUE);
      g.addColorStop(1, i === 0 ? Theme.QUANTUM_BLUE : Theme.ENERGY_CYAN);
      ctx.globalAlpha = p.a;
      ctx.fillStyle = g;
      ctx.beginPath();
      ctx.arc(p.x, p.y, p.r, 0, Math.PI * 2);
      ctx.fill();
      ctx.strokeStyle = 'rgba(255,255,255,0.92)';
      ctx.lineWidth = 1.6;
      ctx.stroke();

      // 聚焦环
      if (this.focusId === node.id) {
        ctx.globalAlpha = 0.85;
        ctx.strokeStyle = Theme.ENERGY_CYAN;
        ctx.lineWidth = 2.4;
        ctx.beginPath();
        ctx.arc(p.x, p.y, p.r + 6, 0, Math.PI * 2);
        ctx.stroke();
      }

      // 标签
      ctx.globalAlpha = 0.92 * p.a;
      ctx.fillStyle = Theme.TEXT_PRIMARY;
      ctx.font = '12px sans-serif';
      ctx.textAlign = 'center';
      ctx.shadowColor = 'rgba(255,255,255,0.95)';
      ctx.shadowBlur = 6;
      ctx.fillText(node.label.substring(0, 8), p.x, p.y + p.r + 18);
      ctx.shadowBlur = 0;
    }
    ctx.globalAlpha = 1;
    ctx.restore();
  }
}
