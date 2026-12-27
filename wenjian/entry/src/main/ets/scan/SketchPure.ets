// 手绘草图纯逻辑（无 @kit 依赖，可离线 Node 转译自测）：
// 笔画/文字标注/尺寸线模型、颜色与预设、校验、序列化（矢量 JSON，可在桌面重绘）。
export interface SketchPoint {
  x: number;
  y: number;
}

export interface SketchStroke {
  id: string;
  color: string;
  width: number;
  points: SketchPoint[];
}

export interface SketchItem {
  id: string;
  kind: string;
  label: string;
  x: number;
  y: number;
}

export interface SketchDimension {
  id: string;
  x1: number;
  y1: number;
  x2: number;
  y2: number;
  length_cm: number;
  source: string;
  label: string;
}

export interface SketchCanvasSize {
  width: number;
  height: number;
}

export interface SketchMeta {
  version: number;
  canvas_size: SketchCanvasSize;
  strokes: SketchStroke[];
  items: SketchItem[];
  dimensions: SketchDimension[];
  scale_note: string;
  exported_png: boolean;
}

export interface SketchValidation {
  ok: boolean;
  errors: string[];
}

export interface SketchColorOption {
  key: string;
  label: string;
  hex: string;
}

export interface SketchPreset {
  kind: string;
  label: string;
  icon: string;
}

export const SKETCH_VERSION: number = 1;
export const SKETCH_CANVAS_W: number = 300;
export const SKETCH_CANVAS_H: number = 400;
export const SKETCH_MAX_POINTS_PER_STROKE: number = 4000;
export const SKETCH_MAX_COORD: number = 20000;

/** 画线颜色：黑 / 红 / 蓝 */
export const SKETCH_COLORS: SketchColorOption[] = [
  { key: 'black', label: '黑', hex: '#111827' },
  { key: 'red', label: '红', hex: '#DC2626' },
  { key: 'blue', label: '蓝', hex: '#2563EB' }
];

/** 标注预设：门/窗/桌/床/沙发/柜/尸体/证物/其他（icon 为小图标字形，画布绘制用） */
export const SKETCH_PRESETS: SketchPreset[] = [
  { kind: 'door', label: '门', icon: '▯' },
  { kind: 'window', label: '窗', icon: '▤' },
  { kind: 'table', label: '桌', icon: '▭' },
  { kind: 'bed', label: '床', icon: '▬' },
  { kind: 'sofa', label: '沙发', icon: '▃' },
  { kind: 'cabinet', label: '柜', icon: '▥' },
  { kind: 'body', label: '尸体', icon: '✕' },
  { kind: 'evidence', label: '证物', icon: '◆' },
  { kind: 'other', label: '其他', icon: '○' }
];

export function findSketchPreset(kind: string): SketchPreset {
  for (const p of SKETCH_PRESETS) {
    if (p.kind === kind) {
      return p;
    }
  }
  return SKETCH_PRESETS[SKETCH_PRESETS.length - 1];
}

export function colorHexByKey(key: string): string {
  for (const c of SKETCH_COLORS) {
    if (c.key === key) {
      return c.hex;
    }
  }
  return SKETCH_COLORS[0].hex;
}

function isFiniteNum(v: number): boolean {
  return typeof v === 'number' && !isNaN(v) && isFinite(v);
}

function round1(v: number): number {
  return Math.round(v * 10) / 10;
}

export function sketchDistancePx(a: SketchPoint, b: SketchPoint): number {
  const dx: number = a.x - b.x;
  const dy: number = a.y - b.y;
  return Math.sqrt(dx * dx + dy * dy);
}

/** 画布像素距离按比例换算为厘米（手动标定比例 cm/px；无比例返回 0） */
export function distanceCmFromPx(a: SketchPoint, b: SketchPoint, cmPerPx: number): number {
  if (!isFiniteNum(cmPerPx) || cmPerPx <= 0) {
    return 0;
  }
  return round1(sketchDistancePx(a, b) * cmPerPx);
}

/** AR 实测米 → 厘米（保留 1 位小数）；非法值返回 0，不造假 */
export function arMetersToCm(meters: number): number {
  if (!isFiniteNum(meters) || meters <= 0) {
    return 0;
  }
  return round1(meters * 100);
}

export function formatDimensionLabel(cm: number): string {
  if (!isFiniteNum(cm) || cm <= 0) {
    return '';
  }
  return `${round1(cm)} cm`;
}

function pointInBounds(p: SketchPoint, w: number, h: number): boolean {
  return isFiniteNum(p.x) && isFiniteNum(p.y) &&
    p.x >= -1 && p.y >= -1 && p.x <= w + 1 && p.y <= h + 1;
}

export function validateStroke(stroke: SketchStroke, canvas: SketchCanvasSize): string[] {
  const errors: string[] = [];
  if (stroke === undefined || stroke === null) {
    errors.push('笔画为空');
    return errors;
  }
  if (stroke.id === undefined || stroke.id.length === 0) {
    errors.push('笔画缺少 id');
  }
  if (stroke.color === undefined || stroke.color.length === 0) {
    errors.push('笔画缺少颜色');
  }
  if (!isFiniteNum(stroke.width) || stroke.width <= 0 || stroke.width > 100) {
    errors.push('笔画线宽非法');
  }
  const pts: SketchPoint[] = stroke.points !== undefined ? stroke.points : [];
  if (pts.length === 0) {
    errors.push('笔画无采样点');
  }
  if (pts.length > SKETCH_MAX_POINTS_PER_STROKE) {
    errors.push('笔画采样点过多');
  }
  for (const p of pts) {
    if (!pointInBounds(p, canvas.width, canvas.height)) {
      errors.push('笔画坐标越界');
      break;
    }
  }
  return errors;
}

export function validateSketchMeta(meta: SketchMeta): SketchValidation {
  const errors: string[] = [];
  if (meta === undefined || meta === null) {
    return { ok: false, errors: ['草图为空'] };
  }
  if (!isFiniteNum(meta.version) || meta.version < 1) {
    errors.push('版本号非法');
  }
  const size: SketchCanvasSize = meta.canvas_size;
  if (size === undefined || size === null ||
    !isFiniteNum(size.width) || !isFiniteNum(size.height) ||
    size.width <= 0 || size.height <= 0 ||
    size.width > SKETCH_MAX_COORD || size.height > SKETCH_MAX_COORD) {
    errors.push('画布尺寸非法');
  }
  const canvas: SketchCanvasSize = (size !== undefined && size !== null)
    ? size : { width: SKETCH_CANVAS_W, height: SKETCH_CANVAS_H };
  const strokes: SketchStroke[] = meta.strokes !== undefined ? meta.strokes : [];
  for (const s of strokes) {
    const se: string[] = validateStroke(s, canvas);
    for (const e of se) {
      if (errors.indexOf(e) < 0) {
        errors.push(e);
      }
    }
  }
  const items: SketchItem[] = meta.items !== undefined ? meta.items : [];
  for (const it of items) {
    if (it.id === undefined || it.id.length === 0) {
      errors.push('标注缺少 id');
    }
    if (it.label === undefined || it.label.length === 0) {
      errors.push('标注缺少文字');
    }
    if (it.kind === undefined || it.kind.length === 0) {
      errors.push('标注缺少类型');
    }
    if (!pointInBounds({ x: it.x, y: it.y }, canvas.width, canvas.height)) {
      errors.push('标注坐标越界');
    }
  }
  const dims: SketchDimension[] = meta.dimensions !== undefined ? meta.dimensions : [];
  for (const d of dims) {
    if (d.id === undefined || d.id.length === 0) {
      errors.push('尺寸线缺少 id');
    }
    if (!isFiniteNum(d.length_cm) || d.length_cm <= 0) {
      errors.push('尺寸线长度必须大于 0');
    }
    if (d.source !== 'manual' && d.source !== 'ar') {
      errors.push('尺寸线来源非法');
    }
    if (!pointInBounds({ x: d.x1, y: d.y1 }, canvas.width, canvas.height) ||
      !pointInBounds({ x: d.x2, y: d.y2 }, canvas.width, canvas.height)) {
      errors.push('尺寸线端点越界');
    }
    if (d.label === undefined || d.label.length === 0) {
      errors.push('尺寸线缺少文字');
    }
  }
  return { ok: errors.length === 0, errors: errors };
}

export function addStroke(strokes: SketchStroke[], stroke: SketchStroke): SketchStroke[] {
  const out: SketchStroke[] = strokes.slice();
  out.push(stroke);
  return out;
}

export function undoLastStroke(strokes: SketchStroke[]): SketchStroke[] {
  if (strokes.length === 0) {
    return [];
  }
  return strokes.slice(0, strokes.length - 1);
}

export function addSketchItem(items: SketchItem[], item: SketchItem): SketchItem[] {
  const out: SketchItem[] = items.slice();
  out.push(item);
  return out;
}

export function undoLastItem(items: SketchItem[]): SketchItem[] {
  if (items.length === 0) {
    return [];
  }
  return items.slice(0, items.length - 1);
}

/** 手动尺寸线：两点 + 输入长度 cm（必须 > 0） */
export function makeManualDimension(id: string, a: SketchPoint, b: SketchPoint, lengthCm: number): SketchDimension | null {
  if (!isFiniteNum(lengthCm) || lengthCm <= 0) {
    return null;
  }
  if (!isFiniteNum(a.x) || !isFiniteNum(a.y) || !isFiniteNum(b.x) || !isFiniteNum(b.y)) {
    return null;
  }
  const cm: number = round1(lengthCm);
  return {
    id: id, x1: round1(a.x), y1: round1(a.y), x2: round1(b.x), y2: round1(b.y),
    length_cm: cm, source: 'manual', label: formatDimensionLabel(cm)
  };
}

/** AR 尺寸线：两点 + AR 实测米（必须 > 0；不可用/无跟踪时不应调用） */
export function makeArDimension(id: string, a: SketchPoint, b: SketchPoint, meters: number): SketchDimension | null {
  const cm: number = arMetersToCm(meters);
  if (cm <= 0) {
    return null;
  }
  if (!isFiniteNum(a.x) || !isFiniteNum(a.y) || !isFiniteNum(b.x) || !isFiniteNum(b.y)) {
    return null;
  }
  return {
    id: id, x1: round1(a.x), y1: round1(a.y), x2: round1(b.x), y2: round1(b.y),
    length_cm: cm, source: 'ar', label: formatDimensionLabel(cm)
  };
}

export function addDimension(dims: SketchDimension[], dim: SketchDimension): SketchDimension[] {
  const out: SketchDimension[] = dims.slice();
  out.push(dim);
  return out;
}

export function undoLastDimension(dims: SketchDimension[]): SketchDimension[] {
  if (dims.length === 0) {
    return [];
  }
  return dims.slice(0, dims.length - 1);
}

export function buildSketchMeta(canvas: SketchCanvasSize, strokes: SketchStroke[], items: SketchItem[],
  dimensions: SketchDimension[], scaleNote: string, exportedPng: boolean): SketchMeta {
  const sc: SketchStroke[] = [];
  for (const s of strokes) {
    const pts: SketchPoint[] = [];
    for (const p of s.points) {
      pts.push({ x: round1(p.x), y: round1(p.y) });
    }
    sc.push({ id: s.id, color: s.color, width: s.width, points: pts });
  }
  const its: SketchItem[] = [];
  for (const it of items) {
    its.push({ id: it.id, kind: it.kind, label: it.label, x: round1(it.x), y: round1(it.y) });
  }
  const ds: SketchDimension[] = [];
  for (const d of dimensions) {
    ds.push({
      id: d.id, x1: d.x1, y1: d.y1, x2: d.x2, y2: d.y2,
      length_cm: d.length_cm, source: d.source, label: d.label
    });
  }
  return {
    version: SKETCH_VERSION,
    canvas_size: { width: canvas.width, height: canvas.height },
    strokes: sc, items: its, dimensions: ds,
    scale_note: scaleNote !== undefined && scaleNote !== null ? scaleNote : '',
    exported_png: exportedPng === true
  };
}

export function sketchSummary(meta: SketchMeta): string {
  const ns: number = meta.strokes !== undefined ? meta.strokes.length : 0;
  const ni: number = meta.items !== undefined ? meta.items.length : 0;
  const nd: number = meta.dimensions !== undefined ? meta.dimensions.length : 0;
  return `笔画 ${ns} 条 · 标注 ${ni} 个 · 尺寸线 ${nd} 条`;
}

export function serializeSketch(meta: SketchMeta): string {
  return JSON.stringify(meta);
}

export function parseSketch(json: string): SketchMeta | null {
  try {
    const obj: Object = JSON.parse(json) as Object;
    if (obj === null || obj === undefined || typeof obj !== 'object') {
      return null;
    }
    const m: SketchMeta = obj as SketchMeta;
    if (m.canvas_size === undefined || m.canvas_size === null) {
      return null;
    }
    if (m.strokes === undefined) {
      m.strokes = [];
    }
    if (m.items === undefined) {
      m.items = [];
    }
    if (m.dimensions === undefined) {
      m.dimensions = [];
    }
    if (m.scale_note === undefined) {
      m.scale_note = '';
    }
    if (m.version === undefined) {
      m.version = SKETCH_VERSION;
    }
    if (m.exported_png === undefined) {
      m.exported_png = false;
    }
    const v: SketchValidation = validateSketchMeta(m);
    return v.ok ? m : null;
  } catch (e) {
    return null;
  }
}

/** 转为 CaptureService meta 可用的 Record 对象（深拷贝） */
export function sketchMetaToRecord(meta: SketchMeta): Record<string, Object> {
  return JSON.parse(serializeSketch(meta)) as Record<string, Object>;
}

/** 提取 canvas.toDataURL 的 base64 内容；非 PNG data URL 返回空串 */
export function extractPngBase64(dataUrl: string): string {
  const prefix: string = 'data:image/png;base64,';
  if (dataUrl === undefined || dataUrl === null || dataUrl.indexOf(prefix) !== 0) {
    return '';
  }
  const b64: string = dataUrl.substring(prefix.length).trim();
  return b64.length > 0 ? b64 : '';
}
