// 现场手绘草图 + 测距：
// - Canvas 手绘（黑/红/蓝、线宽、撤销、二次确认清空），点击位置标注门/窗/家具/尸体/证物等；
// - 尺寸标注两条真实路径：①手动点选两点 + 输入长度 cm；②尝试读取 3D 扫描 AR 实时测距
//   （libscan3d.so hitTest/getPointCloud），未处于跟踪状态/无命中时明确提示改用手动输入，不造假；
// - 导出：优先 CanvasRenderingContext2D.toDataURL('image/png') 写 PNG 文件；不可用时回退保存矢量草图 JSON
//   （笔画坐标/标签/尺寸线）并在 meta/界面如实说明；上传 capture.save kind=photo/other，meta.sketch 存草图 JSON。
import { common } from '@kit.AbilityKit';
import { promptAction } from '@kit.ArkUI';
import { util } from '@kit.ArkTS';
import { Theme } from '../theme/Theme';
import { FileUtil } from '../common/FileUtil';
import { sensorSnapshot } from '../common/SensorSnapshot';
import { stepReporter, refs1, refs2 } from '../common/StepReporter';
import {
  CaptureUploadReq,
  CaptureUploadResult,
  GpsInfo,
  OrientationInfo,
  captureService
} from './CaptureService';
import { formatDateTime } from './CapturePure';
import {
  SKETCH_CANVAS_H,
  SKETCH_CANVAS_W,
  SKETCH_COLORS,
  SKETCH_PRESETS,
  SketchColorOption,
  SketchDimension,
  SketchItem,
  SketchMeta,
  SketchPoint,
  SketchPreset,
  SketchStroke,
  addDimension,
  addSketchItem,
  addStroke,
  buildSketchMeta,
  colorHexByKey,
  extractPngBase64,
  findSketchPreset,
  makeArDimension,
  makeManualDimension,
  serializeSketch,
  sketchMetaToRecord,
  sketchSummary,
  undoLastDimension,
  undoLastItem,
  undoLastStroke,
  validateSketchMeta
} from './SketchPure';
import scanModule from 'libscan3d.so';

interface CameraFrameLite {
  width: number;
  height: number;
  tracking: number;
  featureCount: number;
  frameCount: number;
  maxReached: boolean;
}

interface StatsModuleLite {
  getStats: () => CameraFrameLite;
}

interface PointCloudModuleLite {
  getPointCloud: () => Float32Array;
}

interface HitPointLite {
  hit: boolean;
  distance: number;
  x: number;
  y: number;
  z: number;
}

interface HitModuleLite {
  hitTest: (px: number, py: number) => HitPointLite;
}

const MODE_DRAW: string = 'draw';
const MODE_LABEL: string = 'label';
const MODE_DIM: string = 'dim';

const SKETCH_BIG_JSON: number = 30000;

interface SketchModeTab {
  key: string;
  label: string;
}

const SKETCH_MODE_TABS: SketchModeTab[] = [
  { key: MODE_DRAW, label: '手绘' },
  { key: MODE_LABEL, label: '标注' },
  { key: MODE_DIM, label: '尺寸' }
];
const SKETCH_WIDTH_OPTIONS: number[] = [2, 4, 6];

@Component
export struct SketchTool {
  @Prop caseId: string = '';
  @Prop caseLabel: string = '';
  @Prop deviceName: string = '';
  onDone: () => void = (): void => {};
  /** 画布绘制状态变化：绘制中禁用外层滚动，非绘制区仍可滚动查看底部按钮 */
  onDrawStateChange: (drawing: boolean) => void = (_drawing: boolean): void => {};

  @State private strokes: SketchStroke[] = [];
  @State private items: SketchItem[] = [];
  @State private dimensions: SketchDimension[] = [];
  @State private toolMode: string = MODE_DRAW;
  @State private colorKey: string = 'black';
  @State private lineWidth: number = 3;
  @State private pendingDimStart: SketchPoint | null = null;
  @State private pendingDimEnd: SketchPoint | null = null;
  @State private dimCmText: string = '';
  @State private pendingLabelPoint: SketchPoint | null = null;
  @State private labelPickerOpen: boolean = false;
  @State private selectedPresetKind: string = 'door';
  @State private customLabel: string = '';
  @State private clearConfirm: boolean = false;
  @State private scaleNote: string = '画布为示意草图；尺寸线长度为手动输入或 AR 实测(cm)';
  @State private notice: string = '直接触摸画布手绘；可切换颜色/线宽，或切换到标注/尺寸';
  @State private error: string = '';
  @State private arBusy: boolean = false;
  @State private uploading: boolean = false;
  @State private resultText: string = '';
  @State private resultOk: boolean = false;
  @State private resultWarn: boolean = false;
  @State private usedAr: boolean = false;

  private ctx: CanvasRenderingContext2D = new CanvasRenderingContext2D(new RenderingContextSettings(true));
  private canvasReady: boolean = false;
  private drawing: boolean = false;
  private currentPoints: SketchPoint[] = [];
  private currentColor: string = '#111827';
  private currentWidth: number = 3;
  private idSeq: number = 0;
  private ctxReady: boolean = false;

  aboutToAppear(): void {
    try {
      void sensorSnapshot.refresh();
    } catch (e) { /* ignore */ }
  }

  aboutToDisappear(): void {
    if (this.drawing) {
      this.drawing = false;
      this.onDrawStateChange(false);
    }
  }

  private async ensureReady(): Promise<boolean> {
    if (this.ctxReady) {
      return true;
    }
    try {
      const ctx: common.UIAbilityContext = getContext(this) as common.UIAbilityContext;
      if (!FileUtil.isReady()) {
        FileUtil.init(ctx);
      }
      await captureService.ensureInit(ctx);
      this.ctxReady = true;
      return true;
    } catch (e) {
      this.error = `初始化采集服务失败：${JSON.stringify(e)}`;
      return false;
    }
  }

  private errText(e: Object): string {
    if (e instanceof Error) {
      const m: string = (e as Error).message;
      return m.length > 0 ? m : (e as Error).name;
    }
    try {
      return JSON.stringify(e);
    } catch (er) {
      return `${e}`;
    }
  }

  private nextId(prefix: string): string {
    this.idSeq++;
    return `${prefix}_${Date.now().toString(36)}_${this.idSeq}`;
  }

  private clampPoint(x: number, y: number): SketchPoint {
    const cx: number = Math.max(0, Math.min(SKETCH_CANVAS_W, x));
    const cy: number = Math.max(0, Math.min(SKETCH_CANVAS_H, y));
    return { x: Math.round(cx * 10) / 10, y: Math.round(cy * 10) / 10 };
  }

  // ===== 画布绘制 =====

  private redraw(): void {
    if (!this.canvasReady) {
      return;
    }
    const ctx: CanvasRenderingContext2D = this.ctx;
    ctx.clearRect(0, 0, SKETCH_CANVAS_W, SKETCH_CANVAS_H);
    ctx.fillStyle = '#FFFFFF';
    ctx.fillRect(0, 0, SKETCH_CANVAS_W, SKETCH_CANVAS_H);
    // 浅色网格辅助（每 20 单位）
    ctx.strokeStyle = '#EEF2F7';
    ctx.lineWidth = 1;
    for (let gx: number = 20; gx < SKETCH_CANVAS_W; gx += 20) {
      ctx.beginPath();
      ctx.moveTo(gx, 0);
      ctx.lineTo(gx, SKETCH_CANVAS_H);
      ctx.stroke();
    }
    for (let gy: number = 20; gy < SKETCH_CANVAS_H; gy += 20) {
      ctx.beginPath();
      ctx.moveTo(0, gy);
      ctx.lineTo(SKETCH_CANVAS_W, gy);
      ctx.stroke();
    }
    // 笔画
    for (const s of this.strokes) {
      if (s.points.length === 0) {
        continue;
      }
      ctx.beginPath();
      ctx.strokeStyle = s.color;
      ctx.lineWidth = s.width;
      ctx.lineCap = 'round';
      ctx.lineJoin = 'round';
      ctx.moveTo(s.points[0].x, s.points[0].y);
      if (s.points.length === 1) {
        ctx.lineTo(s.points[0].x + 0.5, s.points[0].y + 0.5);
      }
      for (let i: number = 1; i < s.points.length; i++) {
        ctx.lineTo(s.points[i].x, s.points[i].y);
      }
      ctx.stroke();
    }
    // 文字标注（小图标 + 文字）
    for (const it of this.items) {
      const p: SketchPreset = findSketchPreset(it.kind);
      ctx.fillStyle = '#B91C1C';
      ctx.font = '16px sans-serif';
      ctx.fillText(p.icon, it.x - 8, it.y + 4);
      ctx.fillStyle = '#0B1220';
      ctx.font = '12px sans-serif';
      ctx.fillText(it.label, it.x + 10, it.y + 4);
    }
    // 尺寸线
    for (const d of this.dimensions) {
      this.drawDimension(d.x1, d.y1, d.x2, d.y2, d.label, d.source === 'ar' ? '#059669' : '#2563EB');
    }
    // 待完成尺寸线预览
    if (this.pendingDimStart !== null) {
      ctx.fillStyle = '#2563EB';
      ctx.beginPath();
      ctx.arc(this.pendingDimStart.x, this.pendingDimStart.y, 4, 0, Math.PI * 2);
      ctx.fill();
      if (this.pendingDimEnd !== null) {
        this.drawDimension(this.pendingDimStart.x, this.pendingDimStart.y,
          this.pendingDimEnd.x, this.pendingDimEnd.y, '待输入长度', '#93C5FD');
      }
    }
    // 待标注位置十字
    if (this.pendingLabelPoint !== null) {
      const p: SketchPoint = this.pendingLabelPoint;
      ctx.strokeStyle = '#F59E0B';
      ctx.lineWidth = 1.5;
      ctx.beginPath();
      ctx.moveTo(p.x - 8, p.y);
      ctx.lineTo(p.x + 8, p.y);
      ctx.moveTo(p.x, p.y - 8);
      ctx.lineTo(p.x, p.y + 8);
      ctx.stroke();
    }
  }

  private drawDimension(x1: number, y1: number, x2: number, y2: number, label: string, color: string): void {
    const ctx: CanvasRenderingContext2D = this.ctx;
    ctx.strokeStyle = color;
    ctx.lineWidth = 1.5;
    ctx.beginPath();
    ctx.moveTo(x1, y1);
    ctx.lineTo(x2, y2);
    ctx.stroke();
    // 端点短竖线
    ctx.beginPath();
    ctx.moveTo(x1, y1 - 5);
    ctx.lineTo(x1, y1 + 5);
    ctx.moveTo(x2, y2 - 5);
    ctx.lineTo(x2, y2 + 5);
    ctx.stroke();
    // 文字标签（白底）
    const mx: number = (x1 + x2) / 2;
    const my: number = (y1 + y2) / 2;
    ctx.font = '11px sans-serif';
    ctx.fillStyle = '#FFFFFF';
    ctx.fillRect(mx - 32, my - 9, 64, 16);
    ctx.fillStyle = color;
    ctx.fillText(label, mx - 28, my + 3);
  }

  // ===== 触摸事件 =====

  private onCanvasTouch(e: TouchEvent): void {
    // 阻止触摸事件冒泡到父级 Scroll，避免绘制时画布随手指滚动
    e.stopPropagation();
    if (e.touches === undefined || e.touches.length === 0) {
      return;
    }
    const tx: number = e.touches[0].x;
    const ty: number = e.touches[0].y;
    const p: SketchPoint = this.clampPoint(tx, ty);
    const tt: TouchType = e.type;
    if (this.toolMode === MODE_DRAW) {
      this.onDrawTouch(tt, p);
      return;
    }
    if (tt === TouchType.Down) {
      if (this.toolMode === MODE_LABEL) {
        this.onLabelTap(p);
      } else if (this.toolMode === MODE_DIM) {
        this.onDimTap(p);
      }
    }
  }

  private onDrawTouch(tt: TouchType, p: SketchPoint): void {
    if (tt === TouchType.Down) {
      this.drawing = true;
      this.onDrawStateChange(true);
      this.currentColor = colorHexByKey(this.colorKey);
      this.currentWidth = this.lineWidth;
      this.currentPoints = [p];
      const ctx: CanvasRenderingContext2D = this.ctx;
      ctx.fillStyle = this.currentColor;
      ctx.beginPath();
      ctx.arc(p.x, p.y, Math.max(1, this.currentWidth / 2), 0, Math.PI * 2);
      ctx.fill();
      return;
    }
    if (tt === TouchType.Move && this.drawing) {
      const last: SketchPoint = this.currentPoints[this.currentPoints.length - 1];
      const dx: number = p.x - last.x;
      const dy: number = p.y - last.y;
      if (dx * dx + dy * dy < 2.25) {
        return;
      }
      this.currentPoints.push(p);
      const ctx: CanvasRenderingContext2D = this.ctx;
      ctx.beginPath();
      ctx.strokeStyle = this.currentColor;
      ctx.lineWidth = this.currentWidth;
      ctx.lineCap = 'round';
      ctx.lineJoin = 'round';
      ctx.moveTo(last.x, last.y);
      ctx.lineTo(p.x, p.y);
      ctx.stroke();
      return;
    }
    if (tt === TouchType.Up || tt === TouchType.Cancel) {
      if (!this.drawing) {
        return;
      }
      this.drawing = false;
      this.onDrawStateChange(false);
      if (this.currentPoints.length > 0) {
        const stroke: SketchStroke = {
          id: this.nextId('s'),
          color: this.currentColor,
          width: this.currentWidth,
          points: this.currentPoints.slice()
        };
        this.strokes = addStroke(this.strokes, stroke);
        this.notice = `已记录笔画（共 ${this.strokes.length} 条）`;
      }
      this.currentPoints = [];
    }
  }

  private onLabelTap(p: SketchPoint): void {
    this.pendingLabelPoint = p;
    this.labelPickerOpen = true;
    this.customLabel = '';
    this.error = '';
    this.notice = `已点击位置 (${Math.round(p.x)}, ${Math.round(p.y)})，请选择预设或输入标注文字`;
    this.redraw();
  }

  private onDimTap(p: SketchPoint): void {
    this.error = '';
    if (this.pendingDimStart === null) {
      this.pendingDimStart = p;
      this.pendingDimEnd = null;
      this.notice = `已选第 1 点 (${Math.round(p.x)}, ${Math.round(p.y)})，请点击第 2 点`;
    } else if (this.pendingDimEnd === null) {
      this.pendingDimEnd = p;
      this.notice = '已选两点，请输入尺寸长度(cm) 后点“添加尺寸线”';
    } else {
      this.pendingDimStart = p;
      this.pendingDimEnd = null;
      this.notice = '已重新选择第 1 点，请点击第 2 点';
    }
    this.redraw();
  }

  // ===== 标注 / 尺寸操作 =====

  private confirmLabel(kind: string, label: string): void {
    if (this.pendingLabelPoint === null) {
      this.error = '请先在画布上点击标注位置';
      return;
    }
    const text: string = label.trim();
    const preset: SketchPreset = findSketchPreset(kind);
    const finalLabel: string = text.length > 0 ? text : preset.label;
    const item: SketchItem = {
      id: this.nextId('i'),
      kind: kind,
      label: finalLabel,
      x: this.pendingLabelPoint.x,
      y: this.pendingLabelPoint.y
    };
    this.items = addSketchItem(this.items, item);
    this.pendingLabelPoint = null;
    this.labelPickerOpen = false;
    this.customLabel = '';
    this.error = '';
    this.notice = `已标注「${finalLabel}」`;
    this.redraw();
  }

  private cancelLabel(): void {
    this.pendingLabelPoint = null;
    this.labelPickerOpen = false;
    this.customLabel = '';
    this.redraw();
  }

  private addManualDimension(): void {
    this.error = '';
    if (!this.toolModeIsDim()) {
      this.toolMode = MODE_DIM;
    }
    let a: SketchPoint;
    let b: SketchPoint;
    let autoCenter: boolean = false;
    if (this.pendingDimStart !== null && this.pendingDimEnd !== null) {
      a = this.pendingDimStart;
      b = this.pendingDimEnd;
    } else if (this.dimCmText.trim().length > 0 && this.pendingDimStart === null) {
      a = { x: SKETCH_CANVAS_W / 2 - 60, y: SKETCH_CANVAS_H / 2 };
      b = { x: SKETCH_CANVAS_W / 2 + 60, y: SKETCH_CANVAS_H / 2 };
      autoCenter = true;
    } else {
      this.error = '请先在画布上点选两个端点（或清空端点后仅输入长度居中绘制）';
      return;
    }
    const cm: number = Number(this.dimCmText.trim());
    if (isNaN(cm) || !isFinite(cm) || cm <= 0) {
      this.error = '请输入大于 0 的尺寸长度(cm)';
      return;
    }
    const dim: SketchDimension | null = makeManualDimension(this.nextId('d'), a, b, cm);
    if (dim === null) {
      this.error = '尺寸线参数非法';
      return;
    }
    this.dimensions = addDimension(this.dimensions, dim);
    this.pendingDimStart = null;
    this.pendingDimEnd = null;
    this.dimCmText = '';
    this.notice = `已添加手动尺寸线：${dim.label}${autoCenter ? '（未点选端点，已居中绘制）' : ''}`;
    this.redraw();
  }

  private resetDimPoints(): void {
    this.pendingDimStart = null;
    this.pendingDimEnd = null;
    this.dimCmText = '';
    this.error = '';
    this.notice = '已清除待添加尺寸线端点';
    this.redraw();
  }

  private toolModeIsDim(): boolean {
    return this.toolMode === MODE_DIM;
  }

  private dimStatusText(): string {
    const a: SketchPoint | null = this.pendingDimStart;
    if (a === null) {
      return '尚未选择端点';
    }
    const b: SketchPoint | null = this.pendingDimEnd;
    if (b === null) {
      return `已选第 1 点 (${Math.round(a.x)}, ${Math.round(a.y)})，请点击第 2 点`;
    }
    return `已选两点 (${Math.round(a.x)}, ${Math.round(a.y)}) → (${Math.round(b.x)}, ${Math.round(b.y)})`;
  }

  private errMsg(e: Object): string {
    if (e instanceof Error) {
      const m: string = (e as Error).message;
      return m.length > 0 ? m : (e as Error).name;
    }
    try {
      return JSON.stringify(e);
    } catch (er) {
      return `${e}`;
    }
  }

  /**
   * AR 测距：尝试读取 3D 扫描 native 模块（libscan3d.so）真实跟踪状态与点云/命中点。
   * 未处于扫描跟踪 / 未命中平面 / 原生模块不可用时明确提示改用手动输入尺寸，绝不伪造数据。
   */
  private async tryArMeasure(): Promise<void> {
    if (this.arBusy) {
      return;
    }
    this.arBusy = true;
    this.error = '';
    this.notice = '正在尝试读取 AR 实时测距（需处于三维扫描跟踪状态）…';
    try {
      let frame: CameraFrameLite | null = null;
      try {
        const statsMod = scanModule as StatsModuleLite;
        frame = statsMod.getStats();
      } catch (e) {
        frame = null;
      }
      if (frame === null || frame === undefined || frame.width <= 0 || frame.height <= 0 ||
        frame.frameCount <= 0 || frame.tracking !== 0) {
        this.error = 'AR 测距不可用（未处于三维扫描跟踪状态或没有相机帧）。请改用“手动输入尺寸”：点选两点后输入长度(cm)。';
        this.notice = '';
        return;
      }
      let meters: number = 0;
      let source: string = '';
      try {
        const pcMod = scanModule as PointCloudModuleLite;
        const pts: Float32Array = pcMod.getPointCloud();
        if (pts !== null && pts !== undefined && pts.length >= 6) {
          const dx: number = pts[0] - pts[3];
          const dy: number = pts[1] - pts[4];
          const dz: number = pts[2] - pts[5];
          const d: number = Math.sqrt(dx * dx + dy * dy + dz * dz);
          if (d > 0.01 && d < 100) {
            meters = d;
            source = '点云最近两点';
          }
        }
      } catch (e) { /* 点云不可用继续尝试 hitTest */ }
      if (meters <= 0) {
        try {
          const hitMod = scanModule as HitModuleLite;
          const h1: HitPointLite = hitMod.hitTest(frame.width * 0.4, frame.height * 0.5);
          const h2: HitPointLite = hitMod.hitTest(frame.width * 0.6, frame.height * 0.5);
          if (h1 !== undefined && h2 !== undefined && h1.hit && h2.hit) {
            const dx: number = h1.x - h2.x;
            const dy: number = h1.y - h2.y;
            const dz: number = h1.z - h2.z;
            const d: number = Math.sqrt(dx * dx + dy * dy + dz * dz);
            if (d > 0.01 && d < 100) {
              meters = d;
              source = 'AR 命中点';
            }
          }
        } catch (e) { /* 命中测试不可用 */ }
      }
      if (meters <= 0) {
        this.error = 'AR 测距不可用（未命中平面或跟踪不稳定）。请改用“手动输入尺寸”：点选两点后输入长度(cm)。';
        this.notice = '';
        return;
      }
      let a: SketchPoint;
      let b: SketchPoint;
      if (this.pendingDimStart !== null && this.pendingDimEnd !== null) {
        a = this.pendingDimStart;
        b = this.pendingDimEnd;
      } else {
        a = { x: SKETCH_CANVAS_W / 2 - 60, y: SKETCH_CANVAS_H / 2 };
        b = { x: SKETCH_CANVAS_W / 2 + 60, y: SKETCH_CANVAS_H / 2 };
      }
      const dim: SketchDimension | null = makeArDimension(this.nextId('d'), a, b, meters);
      if (dim === null) {
        this.error = 'AR 实测距离非法，请改用手动输入尺寸';
        this.notice = '';
        return;
      }
      this.dimensions = addDimension(this.dimensions, dim);
      this.pendingDimStart = null;
      this.pendingDimEnd = null;
      this.usedAr = true;
      this.notice = `AR 测距成功：${meters.toFixed(3)} 米（${source}），已添加尺寸线 ${dim.label}`;
      this.redraw();
    } catch (e) {
      this.error = `AR 测距不可用（${this.errMsg(e as Object)}）。请改用“手动输入尺寸”：点选两点后输入长度(cm)。`;
      this.notice = '';
    } finally {
      this.arBusy = false;
    }
  }

  private undo(): void {
    this.error = '';
    if (this.dimensions.length > 0) {
      this.dimensions = undoLastDimension(this.dimensions);
      this.notice = '已撤销最后一条尺寸线';
    } else if (this.items.length > 0) {
      this.items = undoLastItem(this.items);
      this.notice = '已撤销最后一个标注';
    } else if (this.strokes.length > 0) {
      this.strokes = undoLastStroke(this.strokes);
      this.notice = '已撤销最后一笔';
    } else {
      this.notice = '没有可撤销的内容';
    }
    this.redraw();
  }

  private requestClear(): void {
    if (this.strokes.length === 0 && this.items.length === 0 && this.dimensions.length === 0) {
      this.notice = '画布已为空';
      return;
    }
    this.clearConfirm = true;
  }

  private confirmClear(): void {
    this.strokes = [];
    this.items = [];
    this.dimensions = [];
    this.pendingDimStart = null;
    this.pendingDimEnd = null;
    this.pendingLabelPoint = null;
    this.labelPickerOpen = false;
    this.dimCmText = '';
    this.clearConfirm = false;
    this.usedAr = false;
    this.error = '';
    this.notice = '已清空画布全部内容';
    this.redraw();
  }

  private currentMeta(exportedPng: boolean): SketchMeta {
    return buildSketchMeta(
      { width: SKETCH_CANVAS_W, height: SKETCH_CANVAS_H },
      this.strokes, this.items, this.dimensions, this.scaleNote, exportedPng
    );
  }

  // ===== 导出 PNG / 回退矢量 JSON =====

  private async exportPng(now: number): Promise<string> {
    try {
      const dataUrl: string = this.ctx.toDataURL('image/png');
      const b64: string = extractPngBase64(dataUrl);
      if (b64.length === 0) {
        return '';
      }
      const helper: util.Base64Helper = new util.Base64Helper();
      const bytes: Uint8Array = helper.decodeSync(b64);
      if (bytes.length === 0) {
        return '';
      }
      const dir: string = `${FileUtil.filesDirPath()}/sketches`;
      FileUtil.ensureDir(dir);
      const path: string = `${dir}/sketch_${now}.png`;
      const ab: ArrayBuffer = new ArrayBuffer(bytes.length);
      new Uint8Array(ab).set(bytes);
      FileUtil.writeBytes(path, ab);
      return FileUtil.exists(path) ? path : '';
    } catch (e) {
      return '';
    }
  }

  private async uploadSketch(): Promise<void> {
    if (this.uploading) {
      return;
    }
    if (!(await this.ensureReady())) {
      return;
    }
    if (this.caseId.trim().length === 0) {
      this.error = '请先在顶部选择关联案件';
      return;
    }
    if (this.strokes.length === 0 && this.items.length === 0 && this.dimensions.length === 0) {
      this.error = '草图为空：请先手绘或添加标注/尺寸线';
      return;
    }
    this.uploading = true;
    this.error = '';
    this.resultText = '';
    const now: number = Date.now();
    const title: string = `现场草图-${formatDateTime(now)}`;
    try {
      await sensorSnapshot.refresh();
    } catch (e) { /* 传感器不可用不影响草图上传 */ }
    let pngPath: string = '';
    let pngErr: string = '';
    try {
      pngPath = await this.exportPng(now);
    } catch (e) {
      pngErr = this.errMsg(e as Object);
    }
    const pngOk: boolean = pngPath.length > 0;
    let meta: SketchMeta = this.currentMeta(pngOk);
    const validation = validateSketchMeta(meta);
    if (!validation.ok) {
      this.error = `草图校验失败：${validation.errors.join('；')}`;
      this.uploading = false;
      return;
    }
    const jsonText: string = serializeSketch(meta);
    let localPath: string = pngPath;
    let mime: string = 'image/png';
    let fileName: string = `sketch_${now}.png`;
    let kind: string = 'photo';
    let bigJson: boolean = false;
    if (!pngOk) {
      // 回退：保存矢量草图 JSON（笔画坐标/标签/尺寸线，可在桌面重绘）
      const dir: string = `${FileUtil.filesDirPath()}/sketches`;
      FileUtil.ensureDir(dir);
      localPath = `${dir}/sketch_${now}.json`;
      FileUtil.writeText(localPath, jsonText);
      mime = 'application/json';
      fileName = `sketch_${now}.json`;
      kind = 'other';
      if (!FileUtil.exists(localPath)) {
        this.error = `PNG 与矢量 JSON 导出均失败${pngErr.length > 0 ? '：' + pngErr : ''}`;
        this.uploading = false;
        return;
      }
    } else if (jsonText.length > SKETCH_BIG_JSON) {
      bigJson = true;
      const dir: string = `${FileUtil.filesDirPath()}/sketches`;
      FileUtil.ensureDir(dir);
      const jsonPath: string = `${dir}/sketch_${now}.json`;
      FileUtil.writeText(jsonPath, jsonText);
      meta = buildSketchMeta(
        { width: SKETCH_CANVAS_W, height: SKETCH_CANVAS_H },
        this.strokes, this.items, this.dimensions,
        `${this.scaleNote}；草图 JSON 较大已另存本地矢量文件`, pngOk
      );
    }
    const device: string = this.deviceName.length > 0 ? this.deviceName : captureService.getDeviceModel();
    const metaObj: Record<string, Object> = {
      'device': device,
      'source': 'harmony',
      'sketch_summary': sketchSummary(meta),
      'sketch_export': pngOk ? 'png+vector_json' : 'vector_json_only',
      'sketch_png': pngOk,
      'sketch_png_note': pngOk ? '' : (pngErr.length > 0 ? pngErr : 'Canvas PNG 导出不可用，已改为上传矢量草图 JSON'),
      'sketch_vector_in_meta': !bigJson,
      'sketch_big_json': bigJson,
      'ar_measured': this.usedAr
    };
    if (!bigJson) {
      metaObj['sketch'] = sketchMetaToRecord(meta);
    } else {
      metaObj['sketch_file_name'] = fileName;
      metaObj['sketch_note'] = '草图 JSON 超过 3 万字符，完整矢量数据见同次上传的矢量文件或本机 sketches 目录';
    }
    const gps: GpsInfo | null = captureService.getCachedGps();
    if (gps !== null) {
      const g: Record<string, Object> = { 'lat': gps.lat, 'lng': gps.lng, 'acc': gps.acc };
      metaObj['gps'] = g;
    }
    const ori: OrientationInfo | null = captureService.getCachedOrientation();
    if (ori !== null) {
      const o: Record<string, Object> = { 'azimuth': ori.azimuth, 'pitch': ori.pitch, 'roll': ori.roll };
      metaObj['orientation'] = o;
    }
    captureService.applyTimeMeta(metaObj);
    let sha: string = '';
    try {
      sha = await captureService.sha256File(localPath);
    } catch (e) {
      this.error = `SHA256 计算失败：${this.errMsg(e as Object)}`;
      this.uploading = false;
      return;
    }
    const req: CaptureUploadReq = {
      caseId: this.caseId.trim(),
      kind: kind,
      title: title,
      localPath: localPath,
      mime: mime,
      fileName: fileName,
      meta: metaObj,
      sha256: sha,
      clientId: `cap_${now}_${Math.floor(Math.random() * 1000000)}`
    };
    this.notice = pngOk
      ? `正在上传草图 PNG 与矢量 JSON（${sketchSummary(meta)}）…`
      : 'Canvas PNG 导出不可用，正在上传矢量草图 JSON（可在桌面重绘）…';
    const dstart: Record<string, Object> = {};
    dstart['png'] = pngOk;
    dstart['format'] = pngOk ? 'png' : 'json';
    stepReporter.step('sketch', 'upload_started', this.caseId, this.caseLabel, 'started', dstart,
      refs2('taskId', req.clientId, 'captureRef', fileName));
    try {
      const r: CaptureUploadResult = await captureService.uploadCapture(req);
      this.resultOk = r.ok;
      this.resultWarn = !r.ok && r.queued;
      const rref: Record<string, string> = {};
      if (r.captureId.length > 0) { rref['captureId'] = r.captureId; } else { rref['taskId'] = req.clientId; }
      if (r.evidenceId.length > 0) { rref['evidenceRef'] = r.evidenceId; }
      const dres: Record<string, Object> = {};
      dres['format'] = pngOk ? 'png+json' : 'json';
      dres['status'] = r.status;
      stepReporter.step('sketch', 'uploaded', this.caseId, this.caseLabel,
        r.ok ? 'ok' : (r.queued ? 'queued' : 'failed'), dres, rref);
      if (r.ok) {
        this.resultText = `已上传：${r.code.length > 0 ? r.code : r.captureId}${r.evidenceId.length > 0 ? ' · 证物 ' + r.evidenceId : ''}（${pngOk ? 'PNG+矢量JSON' : '矢量JSON'}）`;
        promptAction.showToast({ message: '草图已上传到犀照' });
      } else if (r.queued) {
        this.resultText = r.status === 'failed_manual'
          ? `需人工处理：${r.message}` : `待同步：${r.message}`;
        promptAction.showToast({ message: r.status === 'failed_manual' ? '上传被拒绝，已存为需人工处理' : '已加入待同步队列' });
      } else {
        this.resultText = `失败：${r.message}`;
        promptAction.showToast({ message: `上传失败：${r.message}` });
      }
    } catch (e) {
      this.resultOk = false;
      this.resultWarn = false;
      this.resultText = `上传异常：${this.errMsg(e as Object)}`;
      this.error = this.resultText;
      stepReporter.step('sketch', 'uploaded', this.caseId, this.caseLabel, 'failed',
        undefined, refs1('taskId', req.clientId));
    } finally {
      this.uploading = false;
    }
  }

  // ===== UI =====

  @Builder
  ModeBar() {
    Flex({ wrap: FlexWrap.Wrap, alignItems: ItemAlign.Center }) {
      ForEach(SKETCH_MODE_TABS, (m: SketchModeTab) => {
        Text(m.label)
          .fontSize(12)
          .fontColor(this.toolMode === m.key ? '#FFFFFF' : Theme.TEXT_PRIMARY)
          .backgroundColor(this.toolMode === m.key ? Theme.QUANTUM_BLUE : Theme.GLASS_STRONG)
          .padding({ left: 12, right: 12, top: 7, bottom: 7 })
          .borderRadius(10)
          .margin({ right: 6, bottom: 6 })
          .onClick((): void => {
            this.toolMode = m.key;
            this.error = '';
            this.notice = m.key === MODE_DRAW ? '手绘模式：触摸画布画线'
              : (m.key === MODE_LABEL ? '标注模式：点击画布位置选择/输入标注' : '尺寸模式：点击画布两点后输入长度(cm)');
            this.redraw();
          })
      }, (m: SketchModeTab) => m.key)
    }.width('100%')
  }

  @Builder
  DrawControls() {
    if (this.toolMode === MODE_DRAW) {
      Column({ space: 6 }) {
        Flex({ wrap: FlexWrap.Wrap, alignItems: ItemAlign.Center }) {
          Text('颜色').fontSize(11).fontColor(Theme.TEXT_SECONDARY).margin({ right: 6, bottom: 4 })
          ForEach(SKETCH_COLORS, (c: SketchColorOption) => {
            Row({ space: 4 }) {
              Row().width(12).height(12).backgroundColor(c.hex).borderRadius(6)
              Text(c.label).fontSize(11)
                .fontColor(this.colorKey === c.key ? '#FFFFFF' : Theme.TEXT_PRIMARY)
            }
            .padding({ left: 8, right: 8, top: 5, bottom: 5 })
            .backgroundColor(this.colorKey === c.key ? Theme.QUANTUM_BLUE : Theme.GLASS_STRONG)
            .borderRadius(8)
            .margin({ right: 6, bottom: 4 })
            .onClick((): void => { this.colorKey = c.key; })
          }, (c: SketchColorOption) => c.key)
        }.width('100%')
        Flex({ wrap: FlexWrap.Wrap, alignItems: ItemAlign.Center }) {
          Text('线宽').fontSize(11).fontColor(Theme.TEXT_SECONDARY).margin({ right: 6, bottom: 4 })
          ForEach(SKETCH_WIDTH_OPTIONS, (w: number) => {
            Text(w === 2 ? '细' : (w === 4 ? '中' : '粗'))
              .fontSize(11)
              .fontColor(this.lineWidth === w ? '#FFFFFF' : Theme.TEXT_PRIMARY)
              .backgroundColor(this.lineWidth === w ? Theme.QUANTUM_BLUE : Theme.GLASS_STRONG)
              .padding({ left: 10, right: 10, top: 5, bottom: 5 })
              .borderRadius(8)
              .margin({ right: 6, bottom: 4 })
              .onClick((): void => { this.lineWidth = w; })
          }, (w: number) => `${w}`)
        }.width('100%')
      }.width('100%').padding(8).backgroundColor(Theme.GLASS_CARD).borderRadius(10)
    }
  }

  @Builder
  LabelPanel() {
    if (this.labelPickerOpen && this.pendingLabelPoint !== null) {
      Column({ space: 6 }) {
        Text(`标注位置 (${Math.round(this.pendingLabelPoint.x)}, ${Math.round(this.pendingLabelPoint.y)})：选择预设或输入文字`)
          .fontSize(11).fontWeight(FontWeight.Medium).fontColor(Theme.TEXT_PRIMARY).width('100%')
        Flex({ wrap: FlexWrap.Wrap }) {
          ForEach(SKETCH_PRESETS, (p: SketchPreset) => {
            Text(`${p.icon} ${p.label}`)
              .fontSize(11)
              .fontColor(this.selectedPresetKind === p.kind ? '#FFFFFF' : Theme.TEXT_PRIMARY)
              .backgroundColor(this.selectedPresetKind === p.kind ? Theme.QUANTUM_BLUE : Theme.GLASS_STRONG)
              .padding({ left: 8, right: 8, top: 6, bottom: 6 })
              .borderRadius(8)
              .margin({ right: 6, bottom: 6 })
              .onClick((): void => { this.selectedPresetKind = p.kind; })
          }, (p: SketchPreset) => p.kind)
        }.width('100%')
        TextInput({ placeholder: '自定义文字（可空，默认用预设名称）', text: this.customLabel })
          .onChange((v: string): void => { this.customLabel = v; })
        Row({ space: 8 }) {
          Button('确认标注').layoutWeight(1).height(38).type(ButtonType.Capsule)
            .backgroundColor(Theme.QUANTUM_BLUE).fontColor('#FFFFFF').fontSize(12)
            .onClick((): void => { this.confirmLabel(this.selectedPresetKind, this.customLabel); })
          Button('取消').layoutWeight(1).height(38).type(ButtonType.Capsule)
            .backgroundColor(Theme.GLASS_STRONG).fontColor(Theme.TEXT_PRIMARY).fontSize(12)
            .onClick((): void => { this.cancelLabel(); })
        }.width('100%')
      }
      .width('100%').padding(10).backgroundColor('rgba(245,158,11,0.12)').borderRadius(12)
      .border({ width: 1, color: Theme.WARNING })
    }
  }

  @Builder
  DimPanel() {
    if (this.toolMode === MODE_DIM) {
      Column({ space: 6 }) {
        Text('尺寸标注：点击画布选两点（或直接输入长度居中绘制）')
          .fontSize(11).fontColor(Theme.TEXT_SECONDARY).width('100%')
        Text(this.dimStatusText())
          .fontSize(10).fontColor(Theme.TEXT_TERTIARY).width('100%')
        TextInput({ placeholder: '尺寸长度 (cm)，例如 250', text: this.dimCmText })
          .type(InputType.Number)
          .onChange((v: string): void => { this.dimCmText = v; })
        Row({ space: 8 }) {
          Button('添加尺寸线（手动）').layoutWeight(1).height(38).type(ButtonType.Capsule)
            .backgroundColor(Theme.QUANTUM_BLUE).fontColor('#FFFFFF').fontSize(12)
            .onClick((): void => { this.addManualDimension(); })
          Button(this.arBusy ? 'AR 测距中…' : 'AR 测距').layoutWeight(1).height(38).type(ButtonType.Capsule)
            .backgroundColor(Theme.ACCENT_PURPLE).fontColor('#FFFFFF').fontSize(12)
            .enabled(!this.arBusy)
            .onClick((): void => { void this.tryArMeasure(); })
        }.width('100%')
        Row({ space: 8 }) {
          Text('清除待添加端点').fontSize(11).fontColor(Theme.TEXT_SECONDARY)
            .padding({ top: 4, bottom: 4 })
            .onClick((): void => { this.resetDimPoints(); })
          Text('AR 测距需在三维扫描跟踪中；不可用时请手动输入尺寸').fontSize(9).fontColor(Theme.TEXT_TERTIARY).layoutWeight(1)
        }.width('100%')
      }.width('100%').padding(10).backgroundColor(Theme.GLASS_CARD).borderRadius(12)
      .border({ width: 1, color: Theme.GLASS_BORDER })
    }
  }

  build() {
    Column({ space: 10 }) {
      Row({ space: 8 }) {
        Text('手绘草图与测距').fontSize(18).fontWeight(FontWeight.Bold).fontColor(Theme.TEXT_PRIMARY).layoutWeight(1)
        Text('返回采集中心').fontSize(11).fontColor(Theme.QUANTUM_BLUE).onClick((): void => { this.onDone(); })
      }.width('100%')

      Text(this.caseId.length > 0 ? `关联案件：${this.caseLabel.length > 0 ? this.caseLabel : this.caseId}` : '未选择案件：请返回采集中心顶部选择案件')
        .fontSize(11).fontColor(this.caseId.length > 0 ? Theme.TEXT_SECONDARY : Theme.WARNING).width('100%')

      this.ModeBar()
      this.DrawControls()
      this.LabelPanel()
      this.DimPanel()

      Column({ space: 4 }) {
        Canvas(this.ctx)
          .width(SKETCH_CANVAS_W)
          .height(SKETCH_CANVAS_H)
          .backgroundColor('#FFFFFF')
          .borderRadius(10)
          .border({ width: 1, color: Theme.GLASS_BORDER })
          .onReady((): void => {
            this.canvasReady = true;
            this.redraw();
          })
          .onTouch((e: TouchEvent): void => { this.onCanvasTouch(e); })
      }
      .width('100%').alignItems(HorizontalAlign.Center)

      Row({ space: 8 }) {
        Button('撤销').layoutWeight(1).height(36).type(ButtonType.Capsule)
          .backgroundColor(Theme.GLASS_STRONG).fontColor(Theme.TEXT_PRIMARY).fontSize(11)
          .onClick((): void => { this.undo(); })
        Button('清空').layoutWeight(1).height(36).type(ButtonType.Capsule)
          .backgroundColor('rgba(239,68,68,0.12)').fontColor(Theme.ERROR).fontSize(11)
          .onClick((): void => { this.requestClear(); })
        Text(`笔画 ${this.strokes.length} · 标注 ${this.items.length} · 尺寸 ${this.dimensions.length}`)
          .fontSize(10).fontColor(Theme.TEXT_SECONDARY).layoutWeight(1.4).textAlign(TextAlign.End)
      }.width('100%')

      if (this.clearConfirm) {
        Column({ space: 6 }) {
          Text('确认清空全部草图内容？此操作会移除全部笔画、标注与尺寸线').fontSize(11).fontColor(Theme.WARNING).width('100%')
          Row({ space: 8 }) {
            Button('取消').layoutWeight(1).height(36).type(ButtonType.Capsule)
              .backgroundColor(Theme.GLASS_STRONG).fontColor(Theme.TEXT_PRIMARY).fontSize(11)
              .onClick((): void => { this.clearConfirm = false; })
            Button('确认清空').layoutWeight(1).height(36).type(ButtonType.Capsule)
              .backgroundColor(Theme.ERROR).fontColor('#FFFFFF').fontSize(11)
              .onClick((): void => { this.confirmClear(); })
          }.width('100%')
        }.width('100%').padding(8).backgroundColor('rgba(239,68,68,0.08)').borderRadius(10)
      }

      TextInput({ placeholder: '比例/说明（可选，写入 scale_note）', text: this.scaleNote })
        .onChange((v: string): void => { this.scaleNote = v; })
      Text('导出说明：优先 Canvas.toDataURL 导出 PNG 并同时携带矢量 JSON（笔画/标注/尺寸线）；若 PNG 导出不可用则改为保存并上传矢量 JSON，可在桌面重绘或据此生成平面图。')
        .fontSize(9).fontColor(Theme.TEXT_TERTIARY).width('100%')

      Button(this.uploading ? '正在导出并上传…' : '保存并上传草图（现场草图-时间）')
        .width('100%').height(46).type(ButtonType.Capsule)
        .backgroundColor(Theme.ACCENT_PURPLE).fontColor('#FFFFFF').fontSize(13)
        .enabled(!this.uploading)
        .onClick((): void => { void this.uploadSketch(); })

      if (this.notice.length > 0) {
        Text(this.notice).fontSize(11).fontColor(Theme.TEXT_SECONDARY).width('100%')
      }
      if (this.error.length > 0) {
        Text(this.error).fontSize(11).fontColor(Theme.ERROR).width('100%').padding(8)
          .backgroundColor('rgba(239,68,68,0.06)').borderRadius(8)
      }
      if (this.resultText.length > 0) {
        Text(this.resultText)
          .fontSize(11)
          .fontColor(this.resultOk ? Theme.SUCCESS : (this.resultWarn ? Theme.WARNING : Theme.ERROR))
          .width('100%').padding(8).backgroundColor(Theme.GLASS_CARD).borderRadius(10)
      }
      Text('提示：上传成功后可回传桌面犀照查看草图；本工具仅记录采集草图，不做自动平面图重建。')
        .fontSize(9).fontColor(Theme.TEXT_TERTIARY).width('100%')
    }
    .width('100%').padding(12)
  }
}
